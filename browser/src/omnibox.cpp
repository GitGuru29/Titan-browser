#include "omnibox.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <sstream>

namespace titan {

Omnibox::Omnibox(BrowserConfig* config, Database* db, LetheManager* lethe, OmniboxCallbacks cb)
    : config_(config), db_(db), lethe_(lethe), cb_(std::move(cb)) {
    wrap_ = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_style_context_add_class(gtk_widget_get_style_context(wrap_), "titan-omnibox-wrap");
    gtk_widget_set_hexpand(wrap_, TRUE);

    // Security / TLS badge
    sec_btn_ = gtk_button_new_from_icon_name("system-search-symbolic", GTK_ICON_SIZE_MENU);
    gtk_style_context_add_class(gtk_widget_get_style_context(sec_btn_), "titan-nav-btn");
    gtk_widget_set_tooltip_text(sec_btn_, "Site Security & Connection Info");
    g_signal_connect(sec_btn_, "clicked", G_CALLBACK(+[](GtkButton*, gpointer d) {
        static_cast<Omnibox*>(d)->show_security_popover();
    }), this);
    gtk_box_pack_start(GTK_BOX(wrap_), sec_btn_, FALSE, FALSE, 0);

    // Entry
    entry_ = gtk_entry_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(entry_), "titan-omnibox");
    gtk_entry_set_has_frame(GTK_ENTRY(entry_), FALSE);
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry_), "Search with Lethe or enter address...");
    gtk_widget_set_hexpand(entry_, TRUE);
    gtk_box_pack_start(GTK_BOX(wrap_), entry_, TRUE, TRUE, 0);

    // Zoom pill (hidden at 100%)
    zoom_btn_ = gtk_button_new_with_label("100%");
    gtk_style_context_add_class(gtk_widget_get_style_context(zoom_btn_), "titan-pill-badge");
    gtk_widget_set_tooltip_text(zoom_btn_, "Reset Zoom (Ctrl+0)");
    gtk_widget_set_no_show_all(zoom_btn_, TRUE);
    g_signal_connect(zoom_btn_, "clicked", G_CALLBACK(+[](GtkButton*, gpointer d) {
        auto* self = static_cast<Omnibox*>(d);
        if (self->cb_.on_reset_zoom) self->cb_.on_reset_zoom();
    }), this);
    gtk_box_pack_start(GTK_BOX(wrap_), zoom_btn_, FALSE, FALSE, 2);

    // Bookmark star
    star_btn_ = gtk_button_new_from_icon_name("non-starred-symbolic", GTK_ICON_SIZE_MENU);
    gtk_style_context_add_class(gtk_widget_get_style_context(star_btn_), "titan-nav-btn");
    gtk_widget_set_tooltip_text(star_btn_, "Bookmark this tab (Ctrl+D)");
    g_signal_connect(star_btn_, "clicked", G_CALLBACK(+[](GtkButton*, gpointer d) {
        auto* self = static_cast<Omnibox*>(d);
        if (self->cb_.on_toggle_bookmark) self->cb_.on_toggle_bookmark();
    }), this);
    gtk_box_pack_end(GTK_BOX(wrap_), star_btn_, FALSE, FALSE, 0);

    // Autocomplete suggestion popover (non-modal so typing continues smoothly)
    suggest_pop_ = gtk_popover_new(wrap_);
    gtk_style_context_add_class(gtk_widget_get_style_context(suggest_pop_), "titan-popover");
    gtk_popover_set_modal(GTK_POPOVER(suggest_pop_), FALSE);
    gtk_popover_set_position(GTK_POPOVER(suggest_pop_), GTK_POS_BOTTOM);
    gtk_widget_set_size_request(suggest_pop_, 520, -1);

    suggest_list_ = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(suggest_list_), GTK_SELECTION_SINGLE);
    gtk_container_add(GTK_CONTAINER(suggest_pop_), suggest_list_);

    g_signal_connect(suggest_list_, "row-activated",
                     G_CALLBACK(+[](GtkListBox*, GtkListBoxRow* row, gpointer d) {
                         auto* self = static_cast<Omnibox*>(d);
                         const char* target = static_cast<const char*>(
                             g_object_get_data(G_OBJECT(row), "target-url"));
                         if (target && *target && self->cb_.on_navigate) {
                             std::string url(target);
                             self->hide_suggestions();
                             self->cb_.on_navigate(url);
                         }
                     }),
                     this);

    g_signal_connect(entry_, "activate", G_CALLBACK(+[](GtkEntry* e, gpointer d) {
        auto* self = static_cast<Omnibox*>(d);
        const char* txt = gtk_entry_get_text(e);
        std::string raw = txt ? txt : "";
        self->hide_suggestions();
        if (!raw.empty() && self->cb_.on_navigate) {
            self->cb_.on_navigate(self->resolve_input(raw));
        }
    }), this);

    g_signal_connect(entry_, "changed", G_CALLBACK(+[](GtkEditable* ed, gpointer d) {
        auto* self = static_cast<Omnibox*>(d);
        if (self->updating_text_) return;
        const char* txt = gtk_entry_get_text(GTK_ENTRY(ed));
        self->update_suggestions(txt ? txt : "");
    }), this);

    g_signal_connect(entry_, "key-press-event",
                     G_CALLBACK(+[](GtkWidget*, GdkEventKey* ev, gpointer d) -> gboolean {
                         auto* self = static_cast<Omnibox*>(d);
                         if (ev->keyval == GDK_KEY_Escape) {
                             self->hide_suggestions();
                             return FALSE;
                         }
                         if (ev->keyval == GDK_KEY_Down && gtk_widget_get_visible(self->suggest_pop_)) {
                             GtkListBoxRow* cur = gtk_list_box_get_selected_row(GTK_LIST_BOX(self->suggest_list_));
                             int next_idx = cur ? (gtk_list_box_row_get_index(cur) + 1) : 0;
                             if (GtkListBoxRow* nr = gtk_list_box_get_row_at_index(GTK_LIST_BOX(self->suggest_list_), next_idx)) {
                                 gtk_list_box_select_row(GTK_LIST_BOX(self->suggest_list_), nr);
                                 const char* url = static_cast<const char*>(g_object_get_data(G_OBJECT(nr), "display-text"));
                                 if (url) {
                                     self->updating_text_ = true;
                                     gtk_entry_set_text(GTK_ENTRY(self->entry_), url);
                                     gtk_editable_set_position(GTK_EDITABLE(self->entry_), -1);
                                     self->updating_text_ = false;
                                 }
                             }
                             return TRUE;
                         }
                         if (ev->keyval == GDK_KEY_Up && gtk_widget_get_visible(self->suggest_pop_)) {
                             GtkListBoxRow* cur = gtk_list_box_get_selected_row(GTK_LIST_BOX(self->suggest_list_));
                             int prev_idx = cur ? (gtk_list_box_row_get_index(cur) - 1) : 0;
                             if (prev_idx >= 0) {
                                 if (GtkListBoxRow* pr = gtk_list_box_get_row_at_index(GTK_LIST_BOX(self->suggest_list_), prev_idx)) {
                                     gtk_list_box_select_row(GTK_LIST_BOX(self->suggest_list_), pr);
                                     const char* url = static_cast<const char*>(g_object_get_data(G_OBJECT(pr), "display-text"));
                                     if (url) {
                                         self->updating_text_ = true;
                                         gtk_entry_set_text(GTK_ENTRY(self->entry_), url);
                                         gtk_editable_set_position(GTK_EDITABLE(self->entry_), -1);
                                         self->updating_text_ = false;
                                     }
                                 }
                             }
                             return TRUE;
                         }
                         return FALSE;
                     }),
                     this);

    g_signal_connect(entry_, "focus-out-event",
                     G_CALLBACK(+[](GtkWidget*, GdkEventFocus*, gpointer d) -> gboolean {
                         // Defer slightly so row clicks inside popover register first
                         g_timeout_add(140, [](gpointer p) -> gboolean {
                             static_cast<Omnibox*>(p)->hide_suggestions();
                             return G_SOURCE_REMOVE;
                         }, d);
                         return FALSE;
                     }),
                     this);
}

Omnibox::~Omnibox() = default;

void Omnibox::set_url(const std::string& url) {
    current_url_ = url;
    updating_text_ = true;
    if (url == "titan://newtab" || url == "about:blank") {
        gtk_entry_set_text(GTK_ENTRY(entry_), "");
    } else {
        gtk_entry_set_text(GTK_ENTRY(entry_), url.c_str());
    }
    updating_text_ = false;
    update_security_icon(url);
}

void Omnibox::set_bookmarked(bool bookmarked) {
    bookmarked_ = bookmarked;
    GtkWidget* img = gtk_image_new_from_icon_name(
        bookmarked ? "starred-symbolic" : "non-starred-symbolic", GTK_ICON_SIZE_MENU);
    gtk_button_set_image(GTK_BUTTON(star_btn_), img);
}

void Omnibox::set_zoom_level(double zoom) {
    int pct = static_cast<int>(std::round(zoom * 100.0));
    if (pct == 100) {
        gtk_widget_hide(zoom_btn_);
    } else {
        std::string txt = std::to_string(pct) + "%";
        gtk_button_set_label(GTK_BUTTON(zoom_btn_), txt.c_str());
        gtk_widget_show(zoom_btn_);
    }
}

void Omnibox::focus_and_select() {
    gtk_widget_grab_focus(entry_);
    gtk_editable_select_region(GTK_EDITABLE(entry_), 0, -1);
}

void Omnibox::focus_for_search() {
    updating_text_ = true;
    gtk_entry_set_text(GTK_ENTRY(entry_), "");
    updating_text_ = false;
    gtk_widget_grab_focus(entry_);
}

void Omnibox::update_security_icon(const std::string& url) {
    const char* icon = "system-search-symbolic";
    if (url.rfind("https://", 0) == 0) {
        icon = "channel-secure-symbolic";
    } else if (url.rfind("http://127.0.0.1", 0) == 0 || url.rfind("http://localhost", 0) == 0 ||
               url.rfind("titan://", 0) == 0) {
        icon = "security-high-symbolic";
    } else if (url.rfind("http://", 0) == 0) {
        icon = "channel-insecure-symbolic";
    }
    gtk_button_set_image(GTK_BUTTON(sec_btn_), gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_MENU));
}

static bool looks_like_url(const std::string& s) {
    if (s.empty() || s.find(' ') != std::string::npos) return false;
    if (s.rfind("http://", 0) == 0 || s.rfind("https://", 0) == 0 ||
        s.rfind("titan://", 0) == 0 || s.rfind("file://", 0) == 0 ||
        s.rfind("about:", 0) == 0 || s.rfind("data:", 0) == 0) {
        return true;
    }
    if (s == "localhost" || s.rfind("localhost:", 0) == 0 || s.rfind("localhost/", 0) == 0 ||
        s.rfind("127.0.0.1", 0) == 0) {
        return true;
    }
    auto dot = s.find('.');
    if (dot != std::string::npos && dot > 0 && dot + 1 < s.size()) {
        // Ensure no leading/trailing dot and reasonable TLD
        return s.front() != '.' && s.back() != '.';
    }
    return false;
}

std::string Omnibox::resolve_input(const std::string& raw) const {
    std::string s = raw;
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    if (s.empty()) return "titan://newtab";

    if (s.rfind("http://", 0) == 0 || s.rfind("https://", 0) == 0 ||
        s.rfind("titan://", 0) == 0 || s.rfind("file://", 0) == 0 ||
        s.rfind("about:", 0) == 0) {
        return s;
    }
    if (s == "localhost" || s.rfind("localhost:", 0) == 0 || s.rfind("localhost/", 0) == 0 ||
        s.rfind("127.0.0.1", 0) == 0) {
        return "http://" + s;
    }
    if (looks_like_url(s)) {
        return (config_->https_first ? "https://" : "http://") + s;
    }
    return config_->build_search_url(s, lethe_ && lethe_->is_online());
}

void Omnibox::update_suggestions(const std::string& text) {
    if (text.size() < 2) {
        hide_suggestions();
        return;
    }

    GList* ch = gtk_container_get_children(GTK_CONTAINER(suggest_list_));
    for (GList* it = ch; it; it = it->next) gtk_widget_destroy(GTK_WIDGET(it->data));
    g_list_free(ch);

    auto add_row = [&](const char* icon_name, const std::string& primary,
                       const std::string& secondary, const std::string& target_url,
                       const std::string& display_text) {
        GtkWidget* row = gtk_list_box_row_new();
        gtk_style_context_add_class(gtk_widget_get_style_context(row), "titan-suggestion-row");
        g_object_set_data_full(G_OBJECT(row), "target-url", g_strdup(target_url.c_str()), g_free);
        g_object_set_data_full(G_OBJECT(row), "display-text", g_strdup(display_text.c_str()), g_free);

        GtkWidget* hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        GtkWidget* ico = gtk_image_new_from_icon_name(icon_name, GTK_ICON_SIZE_MENU);
        GtkWidget* lbl1 = gtk_label_new(primary.c_str());
        gtk_label_set_ellipsize(GTK_LABEL(lbl1), PANGO_ELLIPSIZE_END);
        gtk_label_set_xalign(GTK_LABEL(lbl1), 0.0f);

        GtkWidget* lbl2 = gtk_label_new(secondary.c_str());
        gtk_label_set_ellipsize(GTK_LABEL(lbl2), PANGO_ELLIPSIZE_END);
        gtk_label_set_xalign(GTK_LABEL(lbl2), 1.0f);
        gtk_widget_set_opacity(lbl2, 0.6);

        gtk_box_pack_start(GTK_BOX(hbox), ico, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(hbox), lbl1, TRUE, TRUE, 0);
        gtk_box_pack_end(GTK_BOX(hbox), lbl2, FALSE, FALSE, 0);
        gtk_container_add(GTK_CONTAINER(row), hbox);
        gtk_list_box_insert(GTK_LIST_BOX(suggest_list_), row, -1);
    };

    // 1. Primary search / direct go row
    std::string engine_name = (lethe_ && lethe_->is_online() && config_->default_search_engine == "lethe")
        ? "Lethe Metasearch"
        : (config_->default_search_engine == "brave" ? "Brave Search" : "Web Search");
    add_row("system-search-symbolic", text, engine_name, resolve_input(text), text);

    // 2. Bookmarks
    if (db_) {
        for (const auto& bm : db_->search_bookmarks(text, 3)) {
            add_row("starred-symbolic", bm.title, bm.url, bm.url, bm.url);
        }
        // 3. History
        for (const auto& h : db_->search_history(text, 5)) {
            add_row("document-open-recent-symbolic",
                    h.title.empty() ? h.url : h.title, h.url, h.url, h.url);
        }
    }

    gtk_widget_show_all(suggest_list_);
    gtk_popover_popup(GTK_POPOVER(suggest_pop_));
}

void Omnibox::hide_suggestions() {
    if (suggest_pop_ && gtk_widget_get_visible(suggest_pop_)) {
        gtk_popover_popdown(GTK_POPOVER(suggest_pop_));
    }
}

void Omnibox::show_security_popover() {
    GtkWidget* pop = gtk_popover_new(sec_btn_);
    gtk_style_context_add_class(gtk_widget_get_style_context(pop), "titan-popover");

    GtkWidget* vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_set_border_width(GTK_CONTAINER(vbox), 10);

    std::string status_title = "Local / Internal Page";
    std::string detail = "Zero external network requests.";
    if (current_url_.rfind("https://", 0) == 0) {
        status_title = "Connection is Secure (HTTPS)";
        detail = "Encrypted TLS connection + Intelligent Tracking Prevention active.";
    } else if (current_url_.rfind("http://127.0.0.1", 0) == 0 || current_url_.rfind("http://localhost", 0) == 0) {
        status_title = "Local Loopback Service (Lethe / Localhost)";
        detail = "Traffic stays on 127.0.0.1 loopback.";
    } else if (current_url_.rfind("http://", 0) == 0) {
        status_title = "Connection is Not Encrypted (HTTP)";
        detail = "Avoid entering passwords or sensitive information on HTTP pages.";
    }

    GtkWidget* h = gtk_label_new(nullptr);
    std::string markup = "<b>" + status_title + "</b>";
    gtk_label_set_markup(GTK_LABEL(h), markup.c_str());
    gtk_label_set_xalign(GTK_LABEL(h), 0.0f);

    GtkWidget* d = gtk_label_new(detail.c_str());
    gtk_label_set_line_wrap(GTK_LABEL(d), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(d), 38);
    gtk_label_set_xalign(GTK_LABEL(d), 0.0f);
    gtk_widget_set_opacity(d, 0.8);

    gtk_box_pack_start(GTK_BOX(vbox), h, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(vbox), d, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(pop), vbox);

    g_signal_connect(pop, "closed", G_CALLBACK(+[](GtkPopover* p, gpointer) {
        gtk_widget_destroy(GTK_WIDGET(p));
    }), nullptr);

    gtk_widget_show_all(pop);
    gtk_popover_popup(GTK_POPOVER(pop));
}

} // namespace titan

