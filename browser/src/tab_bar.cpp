#include "tab_bar.h"

#include <algorithm>
#include <cctype>

namespace titan {

static const std::vector<std::pair<std::string, std::string>> kGroupColors = {
    {"Violet", "#7C3AED"},
    {"Cyan", "#06B6D4"},
    {"Emerald", "#10B981"},
    {"Amber", "#D97706"},
    {"Rose", "#E11D48"},
    {"Blue", "#2563EB"},
};

TabBar::TabBar(bool incognito, TabBarCallbacks callbacks)
    : incognito_(incognito), cb_(std::move(callbacks)) {
    root_ = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_style_context_add_class(gtk_widget_get_style_context(root_), "titan-tabstrip");

    // Tab search dropdown button on the far left (Chrome-style)
    tab_search_btn_ = gtk_button_new_from_icon_name("pan-down-symbolic", GTK_ICON_SIZE_MENU);
    gtk_style_context_add_class(gtk_widget_get_style_context(tab_search_btn_), "titan-newtab-btn");
    gtk_widget_set_tooltip_text(tab_search_btn_, "Search Tabs (Ctrl+Shift+A)");
    g_signal_connect(tab_search_btn_, "clicked", G_CALLBACK(+[](GtkButton*, gpointer d) {
        auto* self = static_cast<TabBar*>(d);
        self->show_tab_search_popover(self->last_tabs_);
    }), this);
    gtk_box_pack_start(GTK_BOX(root_), tab_search_btn_, FALSE, FALSE, 0);

    // Scrollable tab container
    GtkWidget* scroller = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller),
                                   GTK_POLICY_AUTOMATIC, GTK_POLICY_NEVER);
    gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(scroller), GTK_SHADOW_NONE);
    gtk_widget_set_hexpand(scroller, TRUE);

    tabs_box_ = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
    gtk_container_add(GTK_CONTAINER(scroller), tabs_box_);
    gtk_box_pack_start(GTK_BOX(root_), scroller, TRUE, TRUE, 0);

    // New Tab (+) button
    new_tab_btn_ = gtk_button_new_from_icon_name("list-add-symbolic", GTK_ICON_SIZE_MENU);
    gtk_style_context_add_class(gtk_widget_get_style_context(new_tab_btn_), "titan-newtab-btn");
    gtk_widget_set_tooltip_text(new_tab_btn_, "New Tab (Ctrl+T)");
    g_signal_connect(new_tab_btn_, "clicked", G_CALLBACK(+[](GtkButton*, gpointer d) {
        auto* self = static_cast<TabBar*>(d);
        if (self->cb_.on_new_tab) self->cb_.on_new_tab();
    }), this);
    gtk_box_pack_start(GTK_BOX(root_), new_tab_btn_, FALSE, FALSE, 2);

    if (incognito_) {
        GtkWidget* inc_lbl = gtk_label_new("Incognito");
        gtk_style_context_add_class(gtk_widget_get_style_context(inc_lbl), "titan-incognito-badge");
        gtk_widget_set_valign(inc_lbl, GTK_ALIGN_CENTER);
        gtk_box_pack_end(GTK_BOX(root_), inc_lbl, FALSE, FALSE, 6);
    }

    // Window controls (CSD)
    auto make_win_btn = [&](const char* icon, const char* tip, bool is_close, auto cb_fn) {
        GtkWidget* b = gtk_button_new_from_icon_name(icon, GTK_ICON_SIZE_MENU);
        gtk_style_context_add_class(gtk_widget_get_style_context(b), "titan-win-btn");
        if (is_close) gtk_style_context_add_class(gtk_widget_get_style_context(b), "titan-win-close");
        gtk_widget_set_tooltip_text(b, tip);
        g_signal_connect(b, "clicked", G_CALLBACK(+[](GtkButton*, gpointer d) {
            auto* fn = static_cast<std::function<void()>*>(d);
            if (*fn) (*fn)();
        }), new std::function<void()>(cb_fn));
        return b;
    };

    GtkWidget* close_btn = make_win_btn("window-close-symbolic", "Close Window", true,
                                        [this]() { if (cb_.on_quit_window) cb_.on_quit_window(); });
    GtkWidget* max_btn = make_win_btn("window-maximize-symbolic", "Maximize / Restore", false,
                                      [this]() { if (cb_.on_maximize) cb_.on_maximize(); });
    GtkWidget* min_btn = make_win_btn("window-minimize-symbolic", "Minimize", false,
                                      [this]() { if (cb_.on_minimize) cb_.on_minimize(); });

    gtk_box_pack_end(GTK_BOX(root_), close_btn, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(root_), max_btn, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(root_), min_btn, FALSE, FALSE, 0);
}

TabBar::~TabBar() = default;

void TabBar::rebuild(const std::vector<TabVisualInfo>& tabs,
                     const std::vector<TabGroup>& groups,
                     int active_tab_id) {
    last_tabs_ = tabs;
    last_groups_ = groups;
    active_tab_id_ = active_tab_id;

    // Clear existing widgets inside tabs_box_
    GList* children = gtk_container_get_children(GTK_CONTAINER(tabs_box_));
    for (GList* it = children; it != nullptr; it = it->next) {
        gtk_widget_destroy(GTK_WIDGET(it->data));
    }
    g_list_free(children);

    std::unordered_map<std::string, TabGroup> group_map;
    for (const auto& g : groups) {
        group_map[g.id] = g;
    }

    std::string rendered_group;
    for (const auto& tab : tabs) {
        std::string gcolor;
        if (!tab.group_id.empty()) {
            auto git = group_map.find(tab.group_id);
            if (git != group_map.end()) {
                const TabGroup& grp = git->second;
                gcolor = grp.color;
                if (rendered_group != grp.id) {
                    rendered_group = grp.id;
                    // Group pill header
                    GtkWidget* pill = gtk_button_new_with_label(grp.name.c_str());
                    gtk_style_context_add_class(gtk_widget_get_style_context(pill), "titan-group-pill");
                    GtkCssProvider* prov = gtk_css_provider_new();
                    std::string css = "button.titan-group-pill { background-color: " + grp.color + "; }";
                    gtk_css_provider_load_from_data(prov, css.c_str(), -1, nullptr);
                    gtk_style_context_add_provider(gtk_widget_get_style_context(pill),
                                                   GTK_STYLE_PROVIDER(prov),
                                                   GTK_STYLE_PROVIDER_PRIORITY_USER);
                    g_object_unref(prov);

                    struct ToggleData { TabBar* bar; std::string gid; };
                    auto* td = new ToggleData{this, grp.id};
                    g_signal_connect_data(
                        pill, "clicked",
                        G_CALLBACK(+[](GtkButton*, gpointer d) {
                            auto* td = static_cast<ToggleData*>(d);
                            for (auto& g : td->bar->last_groups_) {
                                if (g.id == td->gid) {
                                    g.collapsed = !g.collapsed;
                                    break;
                                }
                            }
                            td->bar->rebuild(td->bar->last_tabs_, td->bar->last_groups_, td->bar->active_tab_id_);
                        }),
                        td,
                        [](gpointer d, GClosure*) { delete static_cast<ToggleData*>(d); },
                        static_cast<GConnectFlags>(0));
                    gtk_box_pack_start(GTK_BOX(tabs_box_), pill, FALSE, FALSE, 2);
                }
                if (grp.collapsed && tab.id != active_tab_id_) {
                    continue;
                }
            }
        } else {
            rendered_group.clear();
        }

        GtkWidget* w = create_tab_widget(tab, gcolor);
        gtk_box_pack_start(GTK_BOX(tabs_box_), w, FALSE, FALSE, 0);
    }

    gtk_widget_show_all(tabs_box_);
}

GtkWidget* TabBar::create_tab_widget(const TabVisualInfo& info, const std::string& group_color) {
    GtkWidget* event_box = gtk_event_box_new();
    gtk_widget_add_events(event_box, GDK_BUTTON_PRESS_MASK);

    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_style_context_add_class(gtk_widget_get_style_context(box), "titan-tab");
    if (info.id == active_tab_id_) {
        gtk_style_context_add_class(gtk_widget_get_style_context(box), "active");
    }
    if (info.sleeping) {
        gtk_style_context_add_class(gtk_widget_get_style_context(box), "sleeping");
    }

    if (!group_color.empty()) {
        GtkCssProvider* prov = gtk_css_provider_new();
        std::string css = ".titan-tab { border-top: 2px solid " + group_color + "; }";
        gtk_css_provider_load_from_data(prov, css.c_str(), -1, nullptr);
        gtk_style_context_add_provider(gtk_widget_get_style_context(box),
                                       GTK_STYLE_PROVIDER(prov),
                                       GTK_STYLE_PROVIDER_PRIORITY_USER);
        g_object_unref(prov);
    }

    gtk_widget_set_size_request(box, info.pinned ? 38 : 168, 32);

    // Favicon or Loading Spinner
    if (info.loading) {
        GtkWidget* spin = gtk_spinner_new();
        gtk_spinner_start(GTK_SPINNER(spin));
        gtk_widget_set_size_request(spin, 14, 14);
        gtk_box_pack_start(GTK_BOX(box), spin, FALSE, FALSE, 0);
    } else if (info.favicon) {
        GdkPixbuf* scaled = gdk_pixbuf_scale_simple(info.favicon, 16, 16, GDK_INTERP_BILINEAR);
        GtkWidget* img = gtk_image_new_from_pixbuf(scaled ? scaled : info.favicon);
        if (scaled) g_object_unref(scaled);
        gtk_box_pack_start(GTK_BOX(box), img, FALSE, FALSE, 0);
    } else {
        const char* icon = info.sleeping ? "weather-clear-night-symbolic" : "web-browser-symbolic";
        GtkWidget* img = gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_MENU);
        gtk_box_pack_start(GTK_BOX(box), img, FALSE, FALSE, 0);
    }

    if (!info.pinned) {
        std::string label_text = info.sleeping ? ("\xE2\x98\xBE " + info.title) : info.title;
        GtkWidget* lbl = gtk_label_new(label_text.c_str());
        gtk_style_context_add_class(gtk_widget_get_style_context(lbl), "titan-tab-title");
        gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
        gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
        gtk_widget_set_hexpand(lbl, TRUE);
        gtk_box_pack_start(GTK_BOX(box), lbl, TRUE, TRUE, 0);
    }

    // Audio indicator / mute toggle
    if (info.playing_audio || info.muted) {
        const char* aicon = info.muted ? "audio-volume-muted-symbolic" : "audio-volume-high-symbolic";
        GtkWidget* abtn = gtk_button_new_from_icon_name(aicon, GTK_ICON_SIZE_MENU);
        gtk_style_context_add_class(gtk_widget_get_style_context(abtn), "titan-tab-audio");
        gtk_widget_set_tooltip_text(abtn, info.muted ? "Unmute Tab" : "Mute Tab");
        struct AudioData { TabBar* bar; int id; };
        auto* ad = new AudioData{this, info.id};
        g_signal_connect_data(
            abtn, "clicked",
            G_CALLBACK(+[](GtkButton*, gpointer d) {
                auto* ad = static_cast<AudioData*>(d);
                if (ad->bar->cb_.on_toggle_mute) ad->bar->cb_.on_toggle_mute(ad->id);
            }),
            ad,
            [](gpointer d, GClosure*) { delete static_cast<AudioData*>(d); },
            static_cast<GConnectFlags>(0));
        gtk_box_pack_start(GTK_BOX(box), abtn, FALSE, FALSE, 0);
    }

    // Close button (hidden on pinned tabs like Chrome)
    if (!info.pinned) {
        GtkWidget* cbtn = gtk_button_new_from_icon_name("window-close-symbolic", GTK_ICON_SIZE_MENU);
        gtk_style_context_add_class(gtk_widget_get_style_context(cbtn), "titan-tab-close");
        gtk_widget_set_tooltip_text(cbtn, "Close Tab (Ctrl+W)");
        struct CloseData { TabBar* bar; int id; };
        auto* cd = new CloseData{this, info.id};
        g_signal_connect_data(
            cbtn, "clicked",
            G_CALLBACK(+[](GtkButton*, gpointer d) {
                auto* cd = static_cast<CloseData*>(d);
                if (cd->bar->cb_.on_close) cd->bar->cb_.on_close(cd->id);
            }),
            cd,
            [](gpointer d, GClosure*) { delete static_cast<CloseData*>(d); },
            static_cast<GConnectFlags>(0));
        gtk_box_pack_end(GTK_BOX(box), cbtn, FALSE, FALSE, 0);
    }

    std::string tip = info.title;
    if (!info.url.empty()) tip += "\n" + info.url;
    if (info.sleeping) tip += "\n(Sleeping — RAM freed, click to wake)";
    gtk_widget_set_tooltip_text(event_box, tip.c_str());

    gtk_container_add(GTK_CONTAINER(event_box), box);

    struct ClickData { TabBar* bar; TabVisualInfo info; };
    auto* kd = new ClickData{this, info};
    g_signal_connect_data(
        event_box, "button-press-event",
        G_CALLBACK(+[](GtkWidget*, GdkEventButton* ev, gpointer d) -> gboolean {
            auto* kd = static_cast<ClickData*>(d);
            if (ev->button == 1) {
                if (kd->bar->cb_.on_select) kd->bar->cb_.on_select(kd->info.id);
                return TRUE;
            }
            if (ev->button == 2) {
                if (kd->bar->cb_.on_close) kd->bar->cb_.on_close(kd->info.id);
                return TRUE;
            }
            if (ev->button == 3) {
                kd->bar->show_tab_context_menu(kd->info, ev);
                return TRUE;
            }
            return FALSE;
        }),
        kd,
        [](gpointer d, GClosure*) { delete static_cast<ClickData*>(d); },
        static_cast<GConnectFlags>(0));

    return event_box;
}

void TabBar::show_tab_context_menu(const TabVisualInfo& info, GdkEventButton* ev) {
    GtkWidget* menu = gtk_menu_new();

    auto add_item = [&](const char* label, std::function<void()> fn) {
        GtkWidget* item = gtk_menu_item_new_with_label(label);
        auto* heap_fn = new std::function<void()>(std::move(fn));
        g_signal_connect_data(
            item, "activate",
            G_CALLBACK(+[](GtkMenuItem*, gpointer d) {
                auto* f = static_cast<std::function<void()>*>(d);
                if (*f) (*f)();
            }),
            heap_fn,
            [](gpointer d, GClosure*) { delete static_cast<std::function<void()>*>(d); },
            static_cast<GConnectFlags>(0));
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    };

    add_item("New Tab", [this]() { if (cb_.on_new_tab) cb_.on_new_tab(); });
    add_item("Duplicate Tab", [this, id = info.id]() { if (cb_.on_duplicate) cb_.on_duplicate(id); });
    add_item(info.pinned ? "Unpin Tab" : "Pin Tab",
             [this, id = info.id]() { if (cb_.on_toggle_pin) cb_.on_toggle_pin(id); });
    add_item(info.muted ? "Unmute Site" : "Mute Site",
             [this, id = info.id]() { if (cb_.on_toggle_mute) cb_.on_toggle_mute(id); });
    add_item("Sleep Tab (Free RAM)",
             [this, id = info.id]() { if (cb_.on_sleep_tab) cb_.on_sleep_tab(id); });

    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());

    add_item("Add Tab to New Group...", [this, id = info.id]() { prompt_new_group(id); });
    for (const auto& g : last_groups_) {
        std::string lbl = "Move to Group: " + g.name;
        add_item(lbl.c_str(), [this, id = info.id, gid = g.id]() {
            if (cb_.on_assign_group) cb_.on_assign_group(id, gid);
        });
    }
    if (!info.group_id.empty()) {
        add_item("Remove from Group",
                 [this, id = info.id]() { if (cb_.on_remove_from_group) cb_.on_remove_from_group(id); });
    }

    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    add_item("Close Other Tabs",
             [this, id = info.id]() { if (cb_.on_close_others) cb_.on_close_others(id); });
    add_item("Close Tabs to the Right",
             [this, id = info.id]() { if (cb_.on_close_to_right) cb_.on_close_to_right(id); });
    add_item("Close Tab",
             [this, id = info.id]() { if (cb_.on_close) cb_.on_close(id); });

    gtk_widget_show_all(menu);
    gtk_menu_popup_at_pointer(GTK_MENU(menu), reinterpret_cast<GdkEvent*>(ev));
}

void TabBar::prompt_new_group(int tab_id) {
    GtkWidget* toplevel = gtk_widget_get_toplevel(root_);
    GtkWidget* dlg = gtk_dialog_new_with_buttons(
        "New Tab Group",
        GTK_IS_WINDOW(toplevel) ? GTK_WINDOW(toplevel) : nullptr,
        static_cast<GtkDialogFlags>(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
        "_Cancel", GTK_RESPONSE_CANCEL,
        "_Create", GTK_RESPONSE_ACCEPT,
        nullptr);
    GtkWidget* area = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    gtk_container_set_border_width(GTK_CONTAINER(area), 12);
    gtk_box_set_spacing(GTK_BOX(area), 8);

    GtkWidget* entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "Group name (e.g. Research, Work)");
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
    gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_ACCEPT);

    GtkWidget* combo = gtk_combo_box_text_new();
    for (const auto& [name, hex] : kGroupColors) {
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), hex.c_str(), name.c_str());
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(combo), 0);

    gtk_box_pack_start(GTK_BOX(area), gtk_label_new("Group Name:"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(area), entry, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(area), gtk_label_new("Color:"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(area), combo, FALSE, FALSE, 0);
    gtk_widget_show_all(dlg);

    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        const char* raw_name = gtk_entry_get_text(GTK_ENTRY(entry));
        std::string gname = (raw_name && *raw_name) ? raw_name : "Group";
        const char* cid = gtk_combo_box_get_active_id(GTK_COMBO_BOX(combo));
        std::string color = cid ? cid : "#7C3AED";
        if (cb_.on_new_group) cb_.on_new_group(tab_id, gname, color);
    }
    gtk_widget_destroy(dlg);
}

void TabBar::show_tab_search_popover(const std::vector<TabVisualInfo>& tabs) {
    GtkWidget* pop = gtk_popover_new(tab_search_btn_);
    gtk_style_context_add_class(gtk_widget_get_style_context(pop), "titan-popover");
    gtk_widget_set_size_request(pop, 320, 300);

    GtkWidget* vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_set_border_width(GTK_CONTAINER(vbox), 6);

    GtkWidget* search = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(search), "Search open tabs...");
    gtk_box_pack_start(GTK_BOX(vbox), search, FALSE, FALSE, 0);

    GtkWidget* scroller = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(scroller, TRUE);

    GtkWidget* list = gtk_list_box_new();
    gtk_container_add(GTK_CONTAINER(scroller), list);
    gtk_box_pack_start(GTK_BOX(vbox), scroller, TRUE, TRUE, 0);

    struct SearchState {
        TabBar* bar;
        GtkWidget* pop;
        GtkWidget* list;
        std::vector<TabVisualInfo> tabs;
    };
    auto* st = new SearchState{this, pop, list, tabs};

    auto populate = [](SearchState* s, const std::string& filter) {
        GList* ch = gtk_container_get_children(GTK_CONTAINER(s->list));
        for (GList* it = ch; it; it = it->next) gtk_widget_destroy(GTK_WIDGET(it->data));
        g_list_free(ch);

        std::string fl = filter;
        std::transform(fl.begin(), fl.end(), fl.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        for (const auto& t : s->tabs) {
            std::string hay = t.title + " " + t.url;
            std::transform(hay.begin(), hay.end(), hay.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (!fl.empty() && hay.find(fl) == std::string::npos) continue;

            GtkWidget* row = gtk_list_box_row_new();
            gtk_style_context_add_class(gtk_widget_get_style_context(row), "titan-suggestion-row");
            g_object_set_data(G_OBJECT(row), "tab-id", GINT_TO_POINTER(t.id));

            GtkWidget* rbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
            GtkWidget* tlbl = gtk_label_new(t.title.c_str());
            gtk_label_set_xalign(GTK_LABEL(tlbl), 0.0f);
            gtk_label_set_ellipsize(GTK_LABEL(tlbl), PANGO_ELLIPSIZE_END);
            GtkWidget* ulbl = gtk_label_new(t.url.c_str());
            gtk_label_set_xalign(GTK_LABEL(ulbl), 0.0f);
            gtk_label_set_ellipsize(GTK_LABEL(ulbl), PANGO_ELLIPSIZE_END);
            gtk_widget_set_opacity(ulbl, 0.65);

            gtk_box_pack_start(GTK_BOX(rbox), tlbl, FALSE, FALSE, 0);
            gtk_box_pack_start(GTK_BOX(rbox), ulbl, FALSE, FALSE, 0);
            gtk_container_add(GTK_CONTAINER(row), rbox);
            gtk_list_box_insert(GTK_LIST_BOX(s->list), row, -1);
        }
        gtk_widget_show_all(s->list);
    };

    populate(st, "");

    g_signal_connect(search, "search-changed", G_CALLBACK(+[](GtkSearchEntry* e, gpointer d) {
        auto* s = static_cast<SearchState*>(d);
        const char* txt = gtk_entry_get_text(GTK_ENTRY(e));
        // Rebuild list with filter
        GList* ch = gtk_container_get_children(GTK_CONTAINER(s->list));
        for (GList* it = ch; it; it = it->next) gtk_widget_destroy(GTK_WIDGET(it->data));
        g_list_free(ch);

        std::string fl = txt ? txt : "";
        std::transform(fl.begin(), fl.end(), fl.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        for (const auto& t : s->tabs) {
            std::string hay = t.title + " " + t.url;
            std::transform(hay.begin(), hay.end(), hay.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (!fl.empty() && hay.find(fl) == std::string::npos) continue;
            GtkWidget* row = gtk_list_box_row_new();
            gtk_style_context_add_class(gtk_widget_get_style_context(row), "titan-suggestion-row");
            g_object_set_data(G_OBJECT(row), "tab-id", GINT_TO_POINTER(t.id));
            GtkWidget* lbl = gtk_label_new((t.title + " — " + t.url).c_str());
            gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
            gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
            gtk_container_add(GTK_CONTAINER(row), lbl);
            gtk_list_box_insert(GTK_LIST_BOX(s->list), row, -1);
        }
        gtk_widget_show_all(s->list);
    }), st);

    g_signal_connect(list, "row-activated", G_CALLBACK(+[](GtkListBox*, GtkListBoxRow* row, gpointer d) {
        auto* s = static_cast<SearchState*>(d);
        int id = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "tab-id"));
        if (s->bar->cb_.on_select) s->bar->cb_.on_select(id);
        gtk_popover_popdown(GTK_POPOVER(s->pop));
    }), st);

    g_signal_connect_data(
        pop, "closed",
        G_CALLBACK(+[](GtkPopover* p, gpointer) { gtk_widget_destroy(GTK_WIDGET(p)); }),
        st,
        [](gpointer d, GClosure*) { delete static_cast<SearchState*>(d); },
        static_cast<GConnectFlags>(0));

    gtk_container_add(GTK_CONTAINER(pop), vbox);
    gtk_widget_show_all(pop);
    gtk_popover_popup(GTK_POPOVER(pop));
    gtk_widget_grab_focus(search);
}

} // namespace titan

