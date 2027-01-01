#include "browser_tab.h"

#include <algorithm>
#include <cairo.h>
#include <cmath>
#include <cstdlib>
#include <sstream>

namespace titan {

static std::string html_escape_tab(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 16);
    for (char c : in) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

static std::string url_decode_tab(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '+') {
            out.push_back(' ');
        } else if (in[i] == '%' && i + 2 < in.size()) {
            char hex[3] = {in[i + 1], in[i + 2], '\0'};
            char* end = nullptr;
            long val = std::strtol(hex, &end, 16);
            if (end == hex + 2) {
                out.push_back(static_cast<char>(val));
                i += 2;
            } else {
                out.push_back(in[i]);
            }
        } else {
            out.push_back(in[i]);
        }
    }
    return out;
}

static bool match_lethe_uri(const std::string& uri, const BrowserConfig* cfg,
                            std::string* out_search_query = nullptr) {
    std::string base = (cfg && !cfg->lethe_url.empty()) ? cfg->lethe_url : "http://127.0.0.1:8080";
    while (!base.empty() && base.back() == '/') base.pop_back();
    if (base.empty()) return false;

    auto is_prefix_match = [&](const std::string& prefix) -> bool {
        if (uri == prefix) return true;
        if (uri.rfind(prefix + "/", 0) == 0) return true;
        if (uri.rfind(prefix + "?", 0) == 0) return true;
        return false;
    };

    bool matched = is_prefix_match(base);
    // Also catch localhost alias when configured on 127.0.0.1 (or vice versa)
    if (!matched) {
        const std::string loop_ip = "http://127.0.0.1:";
        const std::string loop_host = "http://localhost:";
        if (base.rfind(loop_ip, 0) == 0) {
            matched = is_prefix_match(loop_host + base.substr(loop_ip.size()));
        } else if (base.rfind(loop_host, 0) == 0) {
            matched = is_prefix_match(loop_ip + base.substr(loop_host.size()));
        }
    }

    if (matched && out_search_query) {
        out_search_query->clear();
        auto qmark = uri.find('?');
        if (qmark != std::string::npos) {
            std::istringstream iss(uri.substr(qmark + 1));
            std::string kv;
            while (std::getline(iss, kv, '&')) {
                auto eq = kv.find('=');
                if (eq != std::string::npos && kv.substr(0, eq) == "q") {
                    *out_search_query = url_decode_tab(kv.substr(eq + 1));
                    break;
                }
            }
        }
    }
    return matched;
}

BrowserTab::BrowserTab(int id,
                       WebKitWebContext* web_context,
                       WebKitUserContentManager* content_manager,
                       WebKitSettings* settings,
                       const BrowserConfig* config,
                       BrowserTabCallbacks cb)
    : id_(id),
      config_(config),
      cb_(std::move(cb)),
      last_active_(std::chrono::steady_clock::now()) {
    overlay_ = gtk_overlay_new();

    web_view_ = WEBKIT_WEB_VIEW(g_object_new(
        WEBKIT_TYPE_WEB_VIEW,
        "web-context", web_context,
        "user-content-manager", content_manager,
        "settings", settings,
        nullptr));
    webkit_web_view_set_zoom_level(web_view_, config_ ? config_->default_zoom : 1.0);
    gtk_container_add(GTK_CONTAINER(overlay_), GTK_WIDGET(web_view_));

    // Top 2px loading progress bar
    progress_bar_ = gtk_progress_bar_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(progress_bar_), "titan-progress");
    gtk_widget_set_valign(progress_bar_, GTK_ALIGN_START);
    gtk_widget_set_halign(progress_bar_, GTK_ALIGN_FILL);
    gtk_widget_set_no_show_all(progress_bar_, TRUE);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay_), progress_bar_);

    // Bottom-left Chrome hover link preview pill
    status_label_ = gtk_label_new("");
    gtk_style_context_add_class(gtk_widget_get_style_context(status_label_), "titan-statusbar");
    gtk_label_set_ellipsize(GTK_LABEL(status_label_), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_max_width_chars(GTK_LABEL(status_label_), 64);
    gtk_widget_set_halign(status_label_, GTK_ALIGN_START);
    gtk_widget_set_valign(status_label_, GTK_ALIGN_END);
    gtk_widget_set_no_show_all(status_label_, TRUE);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay_), status_label_);

    build_find_bar();

    // Connect WebKit signals
    g_signal_connect(web_view_, "notify::title", G_CALLBACK(+[](WebKitWebView* v, GParamSpec*, gpointer d) {
        auto* self = static_cast<BrowserTab*>(d);
        if (const char* t = webkit_web_view_get_title(v); t && *t) {
            self->cached_title_ = t;
        }
        self->emit_change();
    }), this);

    g_signal_connect(web_view_, "notify::uri", G_CALLBACK(+[](WebKitWebView* v, GParamSpec*, gpointer d) {
        auto* self = static_cast<BrowserTab*>(d);
        if (const char* u = webkit_web_view_get_uri(v); u && *u) {
            self->cached_url_ = u;
        }
        self->emit_change();
    }), this);

    g_signal_connect(web_view_, "notify::estimated-load-progress",
                     G_CALLBACK(+[](WebKitWebView* v, GParamSpec*, gpointer d) {
                         auto* self = static_cast<BrowserTab*>(d);
                         double p = webkit_web_view_get_estimated_load_progress(v);
                         gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(self->progress_bar_), p);
                         if (p > 0.0 && p < 1.0) {
                             gtk_widget_show(self->progress_bar_);
                         } else {
                             gtk_widget_hide(self->progress_bar_);
                         }
                     }),
                     this);

    g_signal_connect(web_view_, "notify::is-playing-audio",
                     G_CALLBACK(+[](WebKitWebView*, GParamSpec*, gpointer d) {
                         static_cast<BrowserTab*>(d)->emit_change();
                     }),
                     this);

    g_signal_connect(web_view_, "notify::favicon",
                     G_CALLBACK(+[](WebKitWebView*, GParamSpec*, gpointer d) {
                         auto* self = static_cast<BrowserTab*>(d);
                         self->update_favicon();
                         self->emit_change();
                     }),
                     this);

    g_signal_connect(web_view_, "load-changed",
                     G_CALLBACK(+[](WebKitWebView* v, WebKitLoadEvent ev, gpointer d) {
                         auto* self = static_cast<BrowserTab*>(d);
                         if (ev == WEBKIT_LOAD_STARTED) {
                             self->loading_ = true;
                             self->sleeping_ = false;
                             gtk_widget_show(self->progress_bar_);
                         } else if (ev == WEBKIT_LOAD_COMMITTED) {
                             if (const char* u = webkit_web_view_get_uri(v); u && *u) {
                                 self->cached_url_ = u;
                             }
                         } else if (ev == WEBKIT_LOAD_FINISHED) {
                             self->loading_ = false;
                             gtk_widget_hide(self->progress_bar_);
                             if (const char* u = webkit_web_view_get_uri(v); u && *u) {
                                 self->cached_url_ = u;
                             }
                             if (const char* t = webkit_web_view_get_title(v); t && *t) {
                                 self->cached_title_ = t;
                             }
                             if (self->cb_.on_page_committed) {
                                 self->cb_.on_page_committed(self->id_, self->cached_url_, self->cached_title_);
                             }
                         }
                         self->emit_change();
                     }),
                     this);

    g_signal_connect(web_view_, "decide-policy",
                     G_CALLBACK(+[](WebKitWebView* v, WebKitPolicyDecision* decision,
                                    WebKitPolicyDecisionType type, gpointer d) -> gboolean {
                         auto* self = static_cast<BrowserTab*>(d);
                         if (type == WEBKIT_POLICY_DECISION_TYPE_NEW_WINDOW_ACTION) {
                             auto* nav = webkit_navigation_policy_decision_get_navigation_action(
                                 WEBKIT_NAVIGATION_POLICY_DECISION(decision));
                             WebKitURIRequest* req = webkit_navigation_action_get_request(nav);
                             const char* uri = req ? webkit_uri_request_get_uri(req) : nullptr;
                             if (uri && *uri && self->cb_.on_open_new_tab) {
                                 self->cb_.on_open_new_tab(uri, true);
                             }
                             webkit_policy_decision_ignore(decision);
                             return TRUE;
                         }
                         if (type == WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION &&
                             self->config_) {
                             auto* nav = webkit_navigation_policy_decision_get_navigation_action(
                                 WEBKIT_NAVIGATION_POLICY_DECISION(decision));
                             WebKitURIRequest* req = webkit_navigation_action_get_request(nav);
                             const char* uri = req ? webkit_uri_request_get_uri(req) : nullptr;
                             if (uri) {
                                 std::string query;
                                 if (match_lethe_uri(uri, self->config_, &query) &&
                                     self->cb_.is_lethe_online && !self->cb_.is_lethe_online()) {
                                     if (self->cb_.on_lethe_requested) self->cb_.on_lethe_requested();
                                     std::string next_url = query.empty()
                                         ? std::string("titan://lethe?autostart=1")
                                         : self->config_->build_search_url(query, false);
                                     webkit_policy_decision_ignore(decision);
                                     webkit_web_view_load_uri(v, next_url.c_str());
                                     return TRUE;
                                 }
                                 if (self->config_->strip_trackers &&
                                     (std::string(uri).rfind("http://", 0) == 0 ||
                                      std::string(uri).rfind("https://", 0) == 0)) {
                                     bool stripped = false;
                                     std::string clean = AdblockEngine::strip_tracking_params(uri, &stripped);
                                     if (stripped && clean != uri) {
                                         webkit_policy_decision_ignore(decision);
                                         webkit_web_view_load_uri(v, clean.c_str());
                                         return TRUE;
                                     }
                                 }
                             }
                         }
                         return FALSE;
                     }),
                     this);

    g_signal_connect(web_view_, "create",
                     G_CALLBACK(+[](WebKitWebView*, WebKitNavigationAction* nav, gpointer d) -> GtkWidget* {
                         auto* self = static_cast<BrowserTab*>(d);
                         WebKitURIRequest* req = webkit_navigation_action_get_request(nav);
                         const char* uri = req ? webkit_uri_request_get_uri(req) : nullptr;
                         if (uri && *uri && self->cb_.on_open_new_tab) {
                             self->cb_.on_open_new_tab(uri, true);
                         }
                         return nullptr;
                     }),
                     this);

    g_signal_connect(web_view_, "mouse-target-changed",
                     G_CALLBACK(+[](WebKitWebView*, WebKitHitTestResult* hit, guint, gpointer d) {
                         auto* self = static_cast<BrowserTab*>(d);
                         if (webkit_hit_test_result_context_is_link(hit)) {
                             const char* link = webkit_hit_test_result_get_link_uri(hit);
                             if (link && *link) {
                                 gtk_label_set_text(GTK_LABEL(self->status_label_), link);
                                 gtk_widget_show(self->status_label_);
                                 return;
                             }
                         }
                         gtk_widget_hide(self->status_label_);
                     }),
                     this);

    g_signal_connect(web_view_, "permission-request",
                     G_CALLBACK(+[](WebKitWebView* v, WebKitPermissionRequest* req, gpointer d) -> gboolean {
                         auto* self = static_cast<BrowserTab*>(d);
                         const char* kind = "special permission";
                         if (WEBKIT_IS_GEOLOCATION_PERMISSION_REQUEST(req)) kind = "your location";
                         else if (WEBKIT_IS_NOTIFICATION_PERMISSION_REQUEST(req)) kind = "desktop notifications";
                         else if (WEBKIT_IS_USER_MEDIA_PERMISSION_REQUEST(req)) kind = "camera / microphone";
                         else if (WEBKIT_IS_MEDIA_KEY_SYSTEM_PERMISSION_REQUEST(req)) kind = "protected media playback";

                         GtkWidget* top = gtk_widget_get_toplevel(self->overlay_);
                         const char* uri = webkit_web_view_get_uri(v);
                         GtkWidget* dlg = gtk_message_dialog_new(
                             GTK_IS_WINDOW(top) ? GTK_WINDOW(top) : nullptr,
                             GTK_DIALOG_MODAL,
                             GTK_MESSAGE_QUESTION,
                             GTK_BUTTONS_YES_NO,
                             "Allow %s to access %s?",
                             uri ? uri : "this site",
                             kind);
                         int resp = gtk_dialog_run(GTK_DIALOG(dlg));
                         gtk_widget_destroy(dlg);
                         if (resp == GTK_RESPONSE_YES) {
                             webkit_permission_request_allow(req);
                         } else {
                             webkit_permission_request_deny(req);
                         }
                         return TRUE;
                     }),
                     this);

    g_signal_connect(web_view_, "enter-fullscreen",
                     G_CALLBACK(+[](WebKitWebView*, gpointer d) -> gboolean {
                         auto* self = static_cast<BrowserTab*>(d);
                         if (self->cb_.on_fullscreen_changed) self->cb_.on_fullscreen_changed(true);
                         return FALSE;
                     }),
                     this);

    g_signal_connect(web_view_, "leave-fullscreen",
                     G_CALLBACK(+[](WebKitWebView*, gpointer d) -> gboolean {
                         auto* self = static_cast<BrowserTab*>(d);
                         if (self->cb_.on_fullscreen_changed) self->cb_.on_fullscreen_changed(false);
                         return FALSE;
                     }),
                     this);

    g_signal_connect(web_view_, "load-failed",
                     G_CALLBACK(+[](WebKitWebView* v, WebKitLoadEvent, const gchar* failing_uri,
                                    GError* err, gpointer d) -> gboolean {
                         if (err && (g_error_matches(err, WEBKIT_NETWORK_ERROR, WEBKIT_NETWORK_ERROR_CANCELLED) ||
                                     g_error_matches(err, WEBKIT_PLUGIN_ERROR, WEBKIT_PLUGIN_ERROR_WILL_HANDLE_LOAD) ||
                                     g_error_matches(err, WEBKIT_POLICY_ERROR, WEBKIT_POLICY_ERROR_FRAME_LOAD_INTERRUPTED_BY_POLICY_CHANGE))) {
                             return FALSE;
                         }
                         auto* self = static_cast<BrowserTab*>(d);
                         const std::string uri = failing_uri ? failing_uri : "";
                         std::string query;
                         if (match_lethe_uri(uri, self->config_, &query)) {
                             if (self->cb_.on_lethe_requested) self->cb_.on_lethe_requested();
                             std::string target = (!query.empty() && self->config_)
                                 ? self->config_->build_search_url(query, false)
                                 : std::string("titan://lethe?autostart=1");
                             std::string redir =
                                 "<!DOCTYPE html><html><head><meta http-equiv='refresh' content='0;url=" +
                                 html_escape_tab(target) +
                                 "'></head><body style='background:#0b1020;color:#e5e7eb;font-family:sans-serif;padding:40px;'>"
                                 "<p>Redirecting to Lethe diagnostics...</p></body></html>";
                             webkit_web_view_load_alternate_html(v, redir.c_str(), uri.c_str(), nullptr);
                             return TRUE;
                         }

                         const ThemePalette pal = load_archtitan_theme(self->config_ ? self->config_->theme_mode : "auto");
                         const std::string reason = (err && err->message) ? err->message : "Unable to load this page.";
                         std::ostringstream html;
                         html << "<!DOCTYPE html><html><head><meta charset='utf-8'><title>Page Unavailable</title>"
                              << "<style>body{margin:0;min-height:100vh;display:flex;align-items:center;justify-content:center;"
                              << "background:" << pal.crust << ";color:" << pal.text_high
                              << ";font-family:Inter,'JetBrains Mono',sans-serif;}"
                              << ".card{max-width:560px;background:" << pal.mantle << ";border:1px solid " << pal.border
                              << ";border-radius:16px;padding:28px;box-shadow:0 12px 32px rgba(0,0,0,0.35);}"
                              << "h1{margin:0 0 10px;font-size:20px;}"
                              << ".uri{font-family:monospace;font-size:12px;color:" << pal.text_low << ";word-break:break-all;margin-bottom:14px;}"
                              << ".msg{color:" << pal.text_mid << ";font-size:14px;line-height:1.5;margin-bottom:20px;}"
                              << ".actions{display:flex;gap:10px;flex-wrap:wrap;}"
                              << "a.btn{display:inline-block;padding:9px 18px;border-radius:999px;text-decoration:none;font-weight:600;font-size:13px;"
                              << "background:" << pal.accent << ";color:#fff;}"
                              << "a.ghost{background:" << pal.surface0 << ";color:" << pal.text_high << ";}"
                              << "</style></head><body><div class='card'>"
                              << "<h1>Could not load page</h1>"
                              << "<div class='uri'>" << html_escape_tab(uri) << "</div>"
                              << "<div class='msg'>" << html_escape_tab(reason) << "</div>"
                              << "<div class='actions'>"
                              << "<a class='btn' href='" << html_escape_tab(uri) << "'>Try Again</a>"
                              << "<a class='btn ghost' href='titan://newtab'>New Tab</a>"
                              << "</div></div></body></html>";
                         webkit_web_view_load_alternate_html(v, html.str().c_str(), uri.c_str(), nullptr);
                         return TRUE;
                     }),
                     this);

    g_signal_connect(web_view_, "web-process-terminated",
                     G_CALLBACK(+[](WebKitWebView*, WebKitWebProcessTerminationReason, gpointer d) {
                         auto* self = static_cast<BrowserTab*>(d);
                         self->loading_ = false;
                         gtk_widget_hide(self->progress_bar_);
                         self->emit_change();
                     }),
                     this);

    // Find controller signals
    WebKitFindController* fc = webkit_web_view_get_find_controller(web_view_);
    g_signal_connect(fc, "found-text",
                     G_CALLBACK(+[](WebKitFindController*, guint count, gpointer d) {
                         auto* self = static_cast<BrowserTab*>(d);
                         std::string txt = std::to_string(count) + " match" + (count == 1 ? "" : "es");
                         gtk_label_set_text(GTK_LABEL(self->find_count_lbl_), txt.c_str());
                     }),
                     this);
    g_signal_connect(fc, "failed-to-find-text",
                     G_CALLBACK(+[](WebKitFindController*, gpointer d) {
                         auto* self = static_cast<BrowserTab*>(d);
                         gtk_label_set_text(GTK_LABEL(self->find_count_lbl_), "0 matches");
                     }),
                     this);

    WebKitWebInspector* insp = webkit_web_view_get_inspector(web_view_);
    g_signal_connect(insp, "closed", G_CALLBACK(+[](WebKitWebInspector*, gpointer d) {
        static_cast<BrowserTab*>(d)->inspector_open_ = false;
    }), this);

    gtk_widget_show_all(overlay_);
    gtk_widget_hide(progress_bar_);
    gtk_widget_hide(status_label_);
    gtk_widget_hide(find_box_);
}

BrowserTab::~BrowserTab() {
    if (favicon_) {
        g_object_unref(favicon_);
        favicon_ = nullptr;
    }
}

void BrowserTab::build_find_bar() {
    find_box_ = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_style_context_add_class(gtk_widget_get_style_context(find_box_), "titan-findbar");
    gtk_widget_set_halign(find_box_, GTK_ALIGN_END);
    gtk_widget_set_valign(find_box_, GTK_ALIGN_START);
    gtk_widget_set_no_show_all(find_box_, TRUE);

    find_entry_ = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(find_entry_), "Find in page...");
    gtk_entry_set_width_chars(GTK_ENTRY(find_entry_), 24);
    gtk_box_pack_start(GTK_BOX(find_box_), find_entry_, FALSE, FALSE, 0);

    find_count_lbl_ = gtk_label_new("");
    gtk_widget_set_opacity(find_count_lbl_, 0.75);
    gtk_box_pack_start(GTK_BOX(find_box_), find_count_lbl_, FALSE, FALSE, 4);

    find_case_btn_ = gtk_toggle_button_new_with_label("Aa");
    gtk_style_context_add_class(gtk_widget_get_style_context(find_case_btn_), "titan-pill-badge");
    gtk_widget_set_tooltip_text(find_case_btn_, "Match Case");
    g_signal_connect(find_case_btn_, "toggled", G_CALLBACK(+[](GtkToggleButton* b, gpointer d) {
        auto* self = static_cast<BrowserTab*>(d);
        self->find_case_sensitive_ = gtk_toggle_button_get_active(b);
        self->trigger_find();
    }), this);
    gtk_box_pack_start(GTK_BOX(find_box_), find_case_btn_, FALSE, FALSE, 0);

    GtkWidget* prev_btn = gtk_button_new_from_icon_name("go-up-symbolic", GTK_ICON_SIZE_MENU);
    gtk_style_context_add_class(gtk_widget_get_style_context(prev_btn), "titan-nav-btn");
    g_signal_connect(prev_btn, "clicked", G_CALLBACK(+[](GtkButton*, gpointer d) {
        static_cast<BrowserTab*>(d)->find_previous();
    }), this);
    gtk_box_pack_start(GTK_BOX(find_box_), prev_btn, FALSE, FALSE, 0);

    GtkWidget* next_btn = gtk_button_new_from_icon_name("go-down-symbolic", GTK_ICON_SIZE_MENU);
    gtk_style_context_add_class(gtk_widget_get_style_context(next_btn), "titan-nav-btn");
    g_signal_connect(next_btn, "clicked", G_CALLBACK(+[](GtkButton*, gpointer d) {
        static_cast<BrowserTab*>(d)->find_next();
    }), this);
    gtk_box_pack_start(GTK_BOX(find_box_), next_btn, FALSE, FALSE, 0);

    GtkWidget* close_btn = gtk_button_new_from_icon_name("window-close-symbolic", GTK_ICON_SIZE_MENU);
    gtk_style_context_add_class(gtk_widget_get_style_context(close_btn), "titan-nav-btn");
    g_signal_connect(close_btn, "clicked", G_CALLBACK(+[](GtkButton*, gpointer d) {
        static_cast<BrowserTab*>(d)->hide_find_bar();
    }), this);
    gtk_box_pack_start(GTK_BOX(find_box_), close_btn, FALSE, FALSE, 0);

    g_signal_connect(find_entry_, "changed", G_CALLBACK(+[](GtkEditable*, gpointer d) {
        static_cast<BrowserTab*>(d)->trigger_find();
    }), this);

    g_signal_connect(find_entry_, "activate", G_CALLBACK(+[](GtkEntry*, gpointer d) {
        static_cast<BrowserTab*>(d)->find_next();
    }), this);

    g_signal_connect(find_entry_, "key-press-event",
                     G_CALLBACK(+[](GtkWidget*, GdkEventKey* ev, gpointer d) -> gboolean {
                         auto* self = static_cast<BrowserTab*>(d);
                         if (ev->keyval == GDK_KEY_Escape) {
                             self->hide_find_bar();
                             return TRUE;
                         }
                         if ((ev->state & GDK_SHIFT_MASK) && ev->keyval == GDK_KEY_Return) {
                             self->find_previous();
                             return TRUE;
                         }
                         return FALSE;
                     }),
                     this);

    gtk_overlay_add_overlay(GTK_OVERLAY(overlay_), find_box_);
}

void BrowserTab::trigger_find() {
    const char* txt = gtk_entry_get_text(GTK_ENTRY(find_entry_));
    WebKitFindController* fc = webkit_web_view_get_find_controller(web_view_);
    if (!txt || !*txt) {
        webkit_find_controller_search_finish(fc);
        gtk_label_set_text(GTK_LABEL(find_count_lbl_), "");
        return;
    }
    guint32 opts = WEBKIT_FIND_OPTIONS_WRAP_AROUND;
    if (!find_case_sensitive_) opts |= WEBKIT_FIND_OPTIONS_CASE_INSENSITIVE;
    webkit_find_controller_search(fc, txt, opts, 1000);
}

void BrowserTab::show_find_bar() {
    gtk_widget_show_all(find_box_);
    gtk_widget_grab_focus(find_entry_);
    gtk_editable_select_region(GTK_EDITABLE(find_entry_), 0, -1);
}

void BrowserTab::hide_find_bar() {
    webkit_find_controller_search_finish(webkit_web_view_get_find_controller(web_view_));
    gtk_widget_hide(find_box_);
    gtk_widget_grab_focus(GTK_WIDGET(web_view_));
}

void BrowserTab::find_next() {
    webkit_find_controller_search_next(webkit_web_view_get_find_controller(web_view_));
}

void BrowserTab::find_previous() {
    webkit_find_controller_search_previous(webkit_web_view_get_find_controller(web_view_));
}

void BrowserTab::load_url(const std::string& url) {
    sleeping_ = false;
    cached_url_ = url;
    touch_activity();
    webkit_web_view_load_uri(web_view_, url.c_str());
}

void BrowserTab::reload(bool bypass_cache) {
    sleeping_ = false;
    touch_activity();
    if (bypass_cache) {
        webkit_web_view_reload_bypass_cache(web_view_);
    } else {
        webkit_web_view_reload(web_view_);
    }
}

void BrowserTab::stop() {
    webkit_web_view_stop_loading(web_view_);
}

void BrowserTab::go_back() {
    wake_tab();
    webkit_web_view_go_back(web_view_);
}

void BrowserTab::go_forward() {
    wake_tab();
    webkit_web_view_go_forward(web_view_);
}

bool BrowserTab::can_go_back() const {
    return webkit_web_view_can_go_back(web_view_) != FALSE;
}

bool BrowserTab::can_go_forward() const {
    return webkit_web_view_can_go_forward(web_view_) != FALSE;
}

void BrowserTab::sleep_tab() {
    if (sleeping_) return;
    if (const char* u = webkit_web_view_get_uri(web_view_); u && *u) {
        cached_url_ = u;
    }
    if (const char* t = webkit_web_view_get_title(web_view_); t && *t) {
        cached_title_ = t;
    }
    sleeping_ = true;
    loading_ = false;
    webkit_web_view_terminate_web_process(web_view_);
    emit_change();
}

void BrowserTab::wake_tab() {
    touch_activity();
    if (!sleeping_) return;
    sleeping_ = false;
    webkit_web_view_load_uri(web_view_, cached_url_.c_str());
    emit_change();
}

void BrowserTab::touch_activity() {
    last_active_ = std::chrono::steady_clock::now();
}

void BrowserTab::toggle_mute() {
    muted_ = !muted_;
    webkit_web_view_set_is_muted(web_view_, muted_ ? TRUE : FALSE);
    emit_change();
}

bool BrowserTab::is_playing_audio() const {
    return webkit_web_view_is_playing_audio(web_view_) != FALSE;
}

void BrowserTab::set_zoom(double level) {
    level = std::clamp(level, 0.25, 3.0);
    webkit_web_view_set_zoom_level(web_view_, level);
    emit_change();
}

double BrowserTab::zoom() const {
    return webkit_web_view_get_zoom_level(web_view_);
}

void BrowserTab::toggle_inspector() {
    WebKitWebInspector* insp = webkit_web_view_get_inspector(web_view_);
    if (!insp) return;
    if (inspector_open_) {
        webkit_web_inspector_close(insp);
        inspector_open_ = false;
    } else {
        webkit_web_inspector_show(insp);
        inspector_open_ = true;
    }
}

void BrowserTab::print_page() {
    WebKitPrintOperation* op = webkit_print_operation_new(web_view_);
    GtkWidget* top = gtk_widget_get_toplevel(overlay_);
    webkit_print_operation_run_dialog(op, GTK_IS_WINDOW(top) ? GTK_WINDOW(top) : nullptr);
    g_object_unref(op);
}

std::string BrowserTab::url() const {
    if (!sleeping_) {
        if (const char* u = webkit_web_view_get_uri(web_view_); u && *u) return u;
    }
    return cached_url_;
}

std::string BrowserTab::title() const {
    if (!sleeping_) {
        if (const char* t = webkit_web_view_get_title(web_view_); t && *t) return t;
    }
    return cached_title_.empty() ? cached_url_ : cached_title_;
}

void BrowserTab::update_favicon() {
    cairo_surface_t* surf = webkit_web_view_get_favicon(web_view_);
    if (!surf) return;
    int w = cairo_image_surface_get_width(surf);
    int h = cairo_image_surface_get_height(surf);
    if (w <= 0 || h <= 0) return;
    GdkPixbuf* pb = gdk_pixbuf_get_from_surface(surf, 0, 0, w, h);
    if (pb) {
        if (favicon_) g_object_unref(favicon_);
        favicon_ = pb;
    }
}

void BrowserTab::emit_change() {
    if (cb_.on_state_changed) {
        cb_.on_state_changed(id_);
    }
}

} // namespace titan

