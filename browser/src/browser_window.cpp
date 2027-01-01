#include "browser_window.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unistd.h>

namespace titan {

namespace fs = std::filesystem;

static long read_process_rss_mb() {
  std::ifstream f("/proc/self/statm");
  long sz = 0, rss = 0;
  if (f >> sz >> rss) {
    return (rss * sysconf(_SC_PAGESIZE)) / (1024 * 1024);
  }
  return 0;
}

BrowserWindow::BrowserWindow(GtkApplication *app, bool incognito,
                             WindowAppBridge bridge,
                             const std::vector<std::string> &initial_urls)
    : app_(app), incognito_(incognito), bridge_(std::move(bridge)) {
  init_webkit();
  build_ui();
  apply_theme_and_settings();

  // Open initial URLs, restore previous session, or open titan://newtab
  if (!initial_urls.empty()) {
    for (size_t i = 0; i < initial_urls.size(); ++i) {
      open_tab(initial_urls[i], i == initial_urls.size() - 1);
    }
  } else if (!incognito_ && bridge_.config->restore_session && bridge_.db) {
    int active_idx = 0;
    auto saved = bridge_.db->load_session(active_idx);
    if (!saved.empty()) {
      std::unordered_map<std::string, std::string> name_to_gid;
      for (size_t i = 0; i < saved.size(); ++i) {
        std::string gid;
        if (!saved[i].group_name.empty()) {
          auto it = name_to_gid.find(saved[i].group_name);
          if (it == name_to_gid.end()) {
            gid = "grp-" + std::to_string(groups_.size() + 1);
            groups_.push_back(TabGroup{
                gid, saved[i].group_name,
                saved[i].group_color.empty() ? "#7C3AED" : saved[i].group_color,
                false});
            name_to_gid[saved[i].group_name] = gid;
          } else {
            gid = it->second;
          }
        }
        open_tab(saved[i].url, static_cast<int>(i) == active_idx,
                 saved[i].pinned, gid);
      }
    } else {
      open_tab(bridge_.config->homepage, true);
    }
  } else {
    open_tab(bridge_.config->homepage, true);
  }

  // Background tab sleep scheduler (checks every 60s)
  sleep_timer_id_ = g_timeout_add_seconds(
      60,
      [](gpointer d) -> gboolean {
        static_cast<BrowserWindow *>(d)->check_idle_tabs_for_sleep();
        return G_SOURCE_CONTINUE;
      },
      this);

  if (bridge_.lethe) {
    on_lethe_status_updated(bridge_.lethe->status());
  }

  // Watch ~/.config/archtitan/theme.json for live ArchTitan Dark/Light theme switches
  if (const char *home = std::getenv("HOME"); home && *home) {
    fs::path tdir = fs::path(home) / ".config" / "archtitan";
    std::error_code ec;
    fs::create_directories(tdir, ec);
    GFile *tf = g_file_new_for_path((tdir / "theme.json").c_str());
    theme_monitor_ = g_file_monitor_file(tf, G_FILE_MONITOR_NONE, nullptr, nullptr);
    g_object_unref(tf);
    if (theme_monitor_) {
      auto on_theme_changed = +[](GFileMonitor *, GFile *, GFile *,
                                  GFileMonitorEvent ev, gpointer d) {
        if (ev == G_FILE_MONITOR_EVENT_CHANGED ||
            ev == G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT ||
            ev == G_FILE_MONITOR_EVENT_CREATED ||
            ev == G_FILE_MONITOR_EVENT_MOVED_IN) {
          static_cast<BrowserWindow *>(d)->apply_theme_and_settings();
        }
      };
      g_signal_connect(theme_monitor_, "changed", G_CALLBACK(on_theme_changed),
                       this);
    }
  }

  gtk_widget_show_all(window_);
  if (!bridge_.config->show_bookmarks_bar) {
    gtk_widget_hide(bookmarks_bar_);
  }
  gtk_widget_hide(side_panel_);
}

BrowserWindow::~BrowserWindow() {
  if (sleep_timer_id_ != 0) {
    g_source_remove(sleep_timer_id_);
    sleep_timer_id_ = 0;
  }
  if (theme_monitor_) {
    g_file_monitor_cancel(theme_monitor_);
    g_object_unref(theme_monitor_);
    theme_monitor_ = nullptr;
  }
  tabs_.clear();
  if (css_provider_) {
    g_object_unref(css_provider_);
    css_provider_ = nullptr;
  }
  if (webkit_settings_)
    g_object_unref(webkit_settings_);
  if (content_manager_)
    g_object_unref(content_manager_);
  if (web_context_)
    g_object_unref(web_context_);
}

void BrowserWindow::init_webkit() {
  if (incognito_) {
    web_context_ = webkit_web_context_new_ephemeral();
  } else {
    const auto data_dir = BrowserConfig::data_dir() / "webkit-data";
    const auto cache_dir = BrowserConfig::cache_dir() / "webkit-cache";
    try {
      fs::create_directories(data_dir);
      fs::create_directories(cache_dir);
    } catch (...) {
    }

    WebKitWebsiteDataManager *mgr = webkit_website_data_manager_new(
        "base-data-directory", data_dir.c_str(), "base-cache-directory",
        cache_dir.c_str(), nullptr);
    webkit_website_data_manager_set_itp_enabled(
        mgr, bridge_.config->itp_enabled ? TRUE : FALSE);
    web_context_ = webkit_web_context_new_with_website_data_manager(mgr);
    g_object_unref(mgr);

    const auto fav_dir = BrowserConfig::cache_dir() / "favicons";
    try {
      fs::create_directories(fav_dir);
    } catch (...) {
    }
    webkit_web_context_set_favicon_database_directory(web_context_,
                                                      fav_dir.c_str());
  }

  // Multiple secondary processes (site isolation + per-tab memory reclamation
  // on sleep)
  webkit_web_context_set_process_model(
      web_context_, WEBKIT_PROCESS_MODEL_MULTIPLE_SECONDARY_PROCESSES);
  webkit_web_context_set_cache_model(web_context_,
                                     WEBKIT_CACHE_MODEL_DOCUMENT_BROWSER);

  // Register titan:// internal pages
  internal_ctx_.config = bridge_.config;
  internal_ctx_.db = bridge_.db;
  internal_ctx_.lethe = bridge_.lethe;
  internal_ctx_.adblock = bridge_.adblock;
  internal_ctx_.on_config_changed = [this]() {
    apply_theme_and_settings();
    if (bridge_.lethe)
      bridge_.lethe->update_config(*bridge_.config);
  };
  internal_ctx_.on_clear_data = [this]() { clear_browsing_data(); };
  register_titan_scheme(web_context_, &internal_ctx_);

  // Connect download manager signal
  g_signal_connect(
      web_context_, "download-started",
      G_CALLBACK(+[](WebKitWebContext *, WebKitDownload *dl, gpointer d) {
        static_cast<BrowserWindow *>(d)->handle_download_started(dl);
      }),
      this);

  content_manager_ = webkit_user_content_manager_new();
  if (bridge_.adblock && bridge_.adblock->is_ready()) {
    bridge_.adblock->apply_to(content_manager_,
                              bridge_.config->adblock_enabled);
  }

  webkit_settings_ = webkit_settings_new();
  webkit_settings_set_enable_javascript(webkit_settings_, TRUE);
  webkit_settings_set_enable_developer_extras(webkit_settings_, TRUE);
  webkit_settings_set_enable_smooth_scrolling(
      webkit_settings_, bridge_.config->smooth_scrolling ? TRUE : FALSE);
  webkit_settings_set_enable_webgl(webkit_settings_, TRUE);
  webkit_settings_set_enable_webaudio(webkit_settings_, TRUE);
  webkit_settings_set_enable_media_stream(webkit_settings_, TRUE);
  webkit_settings_set_enable_mediasource(webkit_settings_, TRUE);
  webkit_settings_set_enable_back_forward_navigation_gestures(webkit_settings_,
                                                              TRUE);
  webkit_settings_set_javascript_can_open_windows_automatically(
      webkit_settings_, FALSE);
  webkit_settings_set_hardware_acceleration_policy(
      webkit_settings_, bridge_.config->hardware_acceleration
                            ? WEBKIT_HARDWARE_ACCELERATION_POLICY_ALWAYS
                            : WEBKIT_HARDWARE_ACCELERATION_POLICY_NEVER);
  webkit_settings_set_user_agent_with_application_details(
      webkit_settings_, "TitanBrowser", "2.0");
}

void BrowserWindow::build_ui() {
  window_ = gtk_application_window_new(app_);
  gtk_window_set_default_size(GTK_WINDOW(window_), 1320, 840);
  gtk_window_set_title(GTK_WINDOW(window_), incognito_
                                                ? "Titan Browser (Incognito)"
                                                : "Titan Browser");
  gtk_window_set_decorated(GTK_WINDOW(window_),
                           FALSE); // Chrome-style integrated CSD tab strip
  gtk_style_context_add_class(gtk_widget_get_style_context(window_),
                              "titan-window");

  GtkWidget *root_vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_container_add(GTK_CONTAINER(window_), root_vbox);

  chrome_vbox_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_box_pack_start(GTK_BOX(root_vbox), chrome_vbox_, FALSE, FALSE, 0);

  // 1. Chrome-style Tab Strip (also draggable titlebar)
  TabBarCallbacks tcb;
  tcb.on_select = [this](int id) { select_tab(id); };
  tcb.on_close = [this](int id) { close_tab(id); };
  tcb.on_new_tab = [this]() { open_tab("titan://newtab", true); };
  tcb.on_duplicate = [this](int id) {
    if (auto *t = find_tab(id))
      open_tab(t->url(), true, false, t->group_id);
  };
  tcb.on_toggle_pin = [this](int id) {
    if (auto *t = find_tab(id)) {
      t->pinned = !t->pinned;
      // Keep pinned tabs sorted to the left like Chrome
      std::stable_partition(tabs_.begin(), tabs_.end(),
                            [](const auto &ptr) { return ptr->pinned; });
      rebuild_tab_bar();
    }
  };
  tcb.on_toggle_mute = [this](int id) {
    if (auto *t = find_tab(id))
      t->toggle_mute();
  };
  tcb.on_sleep_tab = [this](int id) {
    if (auto *t = find_tab(id)) {
      if (id == active_tab_id_ && tabs_.size() > 1) {
        for (const auto &other : tabs_) {
          if (other->id() != id) {
            select_tab(other->id());
            break;
          }
        }
      }
      t->sleep_tab();
      rebuild_tab_bar();
    }
  };
  tcb.on_new_group = [this](int id, const std::string &name,
                            const std::string &color) {
    std::string gid = "grp-" + std::to_string(groups_.size() + 1);
    groups_.push_back(TabGroup{gid, name, color, false});
    if (auto *t = find_tab(id))
      t->group_id = gid;
    rebuild_tab_bar();
  };
  tcb.on_assign_group = [this](int id, const std::string &gid) {
    if (auto *t = find_tab(id))
      t->group_id = gid;
    rebuild_tab_bar();
  };
  tcb.on_remove_from_group = [this](int id) {
    if (auto *t = find_tab(id))
      t->group_id.clear();
    rebuild_tab_bar();
  };
  tcb.on_close_others = [this](int keep_id) {
    std::vector<int> to_close;
    for (const auto &t : tabs_) {
      if (t->id() != keep_id && !t->pinned)
        to_close.push_back(t->id());
    }
    for (int cid : to_close)
      close_tab(cid);
  };
  tcb.on_close_to_right = [this](int id) {
    bool found = false;
    std::vector<int> to_close;
    for (const auto &t : tabs_) {
      if (found && !t->pinned)
        to_close.push_back(t->id());
      if (t->id() == id)
        found = true;
    }
    for (int cid : to_close)
      close_tab(cid);
  };
  tcb.on_minimize = [this]() { gtk_window_iconify(GTK_WINDOW(window_)); };
  tcb.on_maximize = [this]() {
    if (gtk_window_is_maximized(GTK_WINDOW(window_))) {
      gtk_window_unmaximize(GTK_WINDOW(window_));
    } else {
      gtk_window_maximize(GTK_WINDOW(window_));
    }
  };
  tcb.on_quit_window = [this]() { gtk_window_close(GTK_WINDOW(window_)); };

  tab_bar_ = std::make_unique<TabBar>(incognito_, std::move(tcb));

  // Wrap tab strip in event box so dragging empty area moves window &
  // double-click toggles maximize
  GtkWidget *drag_box = gtk_event_box_new();
  gtk_container_add(GTK_CONTAINER(drag_box), tab_bar_->widget());
  g_signal_connect(
      drag_box, "button-press-event",
      G_CALLBACK(+[](GtkWidget *, GdkEventButton *ev, gpointer d) -> gboolean {
        auto *self = static_cast<BrowserWindow *>(d);
        if (ev->button == 1 && ev->type == GDK_2BUTTON_PRESS) {
          if (gtk_window_is_maximized(GTK_WINDOW(self->window_))) {
            gtk_window_unmaximize(GTK_WINDOW(self->window_));
          } else {
            gtk_window_maximize(GTK_WINDOW(self->window_));
          }
          return TRUE;
        }
        if (ev->button == 1 && ev->type == GDK_BUTTON_PRESS) {
          gtk_window_begin_move_drag(GTK_WINDOW(self->window_),
                                     static_cast<gint>(ev->button),
                                     static_cast<gint>(ev->x_root),
                                     static_cast<gint>(ev->y_root), ev->time);
          return TRUE;
        }
        return FALSE;
      }),
      this);
  gtk_box_pack_start(GTK_BOX(chrome_vbox_), drag_box, FALSE, FALSE, 0);

  // 2. Navigation Toolbar + Omnibox
  build_toolbar();
  gtk_box_pack_start(GTK_BOX(chrome_vbox_), toolbar_, FALSE, FALSE, 0);

  // 3. Bookmarks Bar
  build_bookmarks_bar();
  gtk_box_pack_start(GTK_BOX(chrome_vbox_), bookmarks_bar_, FALSE, FALSE, 0);

  // 4. Main Paned Area: Web Content Stack (left) + Collapsible Side Panel
  // (right)
  main_paned_ = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
  tab_stack_ = gtk_stack_new();
  gtk_stack_set_transition_type(GTK_STACK(tab_stack_),
                                GTK_STACK_TRANSITION_TYPE_NONE);
  gtk_widget_set_hexpand(tab_stack_, TRUE);
  gtk_widget_set_vexpand(tab_stack_, TRUE);
  gtk_paned_pack1(GTK_PANED(main_paned_), tab_stack_, TRUE, FALSE);

  build_side_panel();
  gtk_paned_pack2(GTK_PANED(main_paned_), side_panel_, FALSE, FALSE);

  gtk_box_pack_start(GTK_BOX(root_vbox), main_paned_, TRUE, TRUE, 0);

  // Keyboard shortcuts
  g_signal_connect(
      window_, "key-press-event",
      G_CALLBACK(+[](GtkWidget *, GdkEventKey *ev, gpointer d) -> gboolean {
        return static_cast<BrowserWindow *>(d)->handle_key_press(ev);
      }),
      this);

  g_signal_connect(
      window_, "delete-event",
      G_CALLBACK(+[](GtkWidget *, GdkEvent *, gpointer d) -> gboolean {
        auto *self = static_cast<BrowserWindow *>(d);
        self->save_session();
        return FALSE;
      }),
      this);
}

void BrowserWindow::build_toolbar() {
  toolbar_ = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
  gtk_style_context_add_class(gtk_widget_get_style_context(toolbar_),
                              "titan-toolbar");

  auto make_nav = [](const char *icon, const char *tip) {
    GtkWidget *b = gtk_button_new_from_icon_name(icon, GTK_ICON_SIZE_MENU);
    gtk_style_context_add_class(gtk_widget_get_style_context(b),
                                "titan-nav-btn");
    gtk_widget_set_tooltip_text(b, tip);
    return b;
  };

  back_btn_ = make_nav("go-previous-symbolic",
                       "Back (Alt+Left) — Right-click for history");
  fwd_btn_ = make_nav("go-next-symbolic",
                      "Forward (Alt+Right) — Right-click for history");
  reload_btn_ = make_nav("view-refresh-symbolic", "Reload (Ctrl+R)");
  GtkWidget *home_btn = make_nav("go-home-symbolic", "Home (Alt+Home)");

  g_signal_connect(
      back_btn_, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        if (auto *t = static_cast<BrowserWindow *>(d)->active_tab())
          t->go_back();
      }),
      this);
  g_signal_connect(
      back_btn_, "button-press-event",
      G_CALLBACK(+[](GtkWidget *w, GdkEventButton *ev, gpointer d) -> gboolean {
        if (ev->button == 3) {
          static_cast<BrowserWindow *>(d)->show_history_popup(w, false);
          return TRUE;
        }
        return FALSE;
      }),
      this);

  g_signal_connect(
      fwd_btn_, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        if (auto *t = static_cast<BrowserWindow *>(d)->active_tab())
          t->go_forward();
      }),
      this);
  g_signal_connect(
      fwd_btn_, "button-press-event",
      G_CALLBACK(+[](GtkWidget *w, GdkEventButton *ev, gpointer d) -> gboolean {
        if (ev->button == 3) {
          static_cast<BrowserWindow *>(d)->show_history_popup(w, true);
          return TRUE;
        }
        return FALSE;
      }),
      this);

  g_signal_connect(
      reload_btn_, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        if (auto *t = static_cast<BrowserWindow *>(d)->active_tab()) {
          if (t->is_loading())
            t->stop();
          else
            t->reload(false);
        }
      }),
      this);

  g_signal_connect(home_btn, "clicked",
                   G_CALLBACK(+[](GtkButton *, gpointer d) {
                     auto *self = static_cast<BrowserWindow *>(d);
                     if (auto *t = self->active_tab())
                       t->load_url(self->bridge_.config->homepage);
                   }),
                   this);

  gtk_box_pack_start(GTK_BOX(toolbar_), back_btn_, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(toolbar_), fwd_btn_, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(toolbar_), reload_btn_, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(toolbar_), home_btn, FALSE, FALSE, 0);

  // Omnibox
  OmniboxCallbacks ocb;
  ocb.on_navigate = [this](const std::string &url) {
    if (auto *t = active_tab()) {
      t->load_url(url);
      gtk_widget_grab_focus(GTK_WIDGET(t->web_view()));
    }
  };
  ocb.on_toggle_bookmark = [this]() {
    auto *t = active_tab();
    if (!t || !bridge_.db)
      return;
    const std::string u = t->url();
    if (u.empty() || u.rfind("titan://", 0) == 0)
      return;
    if (bridge_.db->is_bookmarked(u)) {
      bridge_.db->remove_bookmark_by_url(u);
    } else {
      bridge_.db->add_bookmark(u, t->title(), "Bookmarks Bar");
    }
    omnibox_->set_bookmarked(bridge_.db->is_bookmarked(u));
    rebuild_bookmarks_bar();
    refresh_side_panel();
  };
  ocb.on_reset_zoom = [this]() {
    if (auto *t = active_tab())
      t->set_zoom(1.0);
  };
  omnibox_ = std::make_unique<Omnibox>(bridge_.config, bridge_.db,
                                       bridge_.lethe, std::move(ocb));
  gtk_box_pack_start(GTK_BOX(toolbar_), omnibox_->widget(), TRUE, TRUE, 6);

  // Titan Shield Adblock Pill
  shield_btn_ = gtk_button_new_with_label("Shield");
  gtk_style_context_add_class(gtk_widget_get_style_context(shield_btn_),
                              "titan-pill-badge");
  gtk_widget_set_tooltip_text(
      shield_btn_, "Titan Shield — Native DFA Adblock & Tracker Blocker");
  g_signal_connect(shield_btn_, "clicked",
                   G_CALLBACK(+[](GtkButton *, gpointer d) {
                     static_cast<BrowserWindow *>(d)->show_shield_popover();
                   }),
                   this);
  gtk_box_pack_start(GTK_BOX(toolbar_), shield_btn_, FALSE, FALSE, 2);

  // Lethe Metasearch Engine Pill
  lethe_btn_ = gtk_button_new_with_label("Lethe");
  gtk_style_context_add_class(gtk_widget_get_style_context(lethe_btn_),
                              "titan-pill-badge");
  gtk_widget_set_tooltip_text(lethe_btn_, "Lethe Metasearch Engine Status");
  g_signal_connect(lethe_btn_, "clicked",
                   G_CALLBACK(+[](GtkButton *, gpointer d) {
                     static_cast<BrowserWindow *>(d)->show_lethe_popover();
                   }),
                   this);
  gtk_box_pack_start(GTK_BOX(toolbar_), lethe_btn_, FALSE, FALSE, 2);

  // Downloads Button
  dl_btn_ = make_nav("folder-download-symbolic", "Downloads (Ctrl+J)");
  g_signal_connect(dl_btn_, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
                     static_cast<BrowserWindow *>(d)->show_downloads_popover();
                   }),
                   this);
  gtk_box_pack_start(GTK_BOX(toolbar_), dl_btn_, FALSE, FALSE, 0);

  // Side Panel Toggle
  side_btn_ = make_nav("sidebar-show-right-symbolic",
                       "Toggle Side Panel (Bookmarks / History / RAM Saver)");
  g_signal_connect(side_btn_, "clicked",
                   G_CALLBACK(+[](GtkButton *, gpointer d) {
                     auto *self = static_cast<BrowserWindow *>(d);
                     if (gtk_widget_get_visible(self->side_panel_)) {
                       gtk_widget_hide(self->side_panel_);
                     } else {
                       self->refresh_side_panel();
                       gtk_widget_show_all(self->side_panel_);
                     }
                   }),
                   this);
  gtk_box_pack_start(GTK_BOX(toolbar_), side_btn_, FALSE, FALSE, 0);

  // 3-Dot Chrome App Menu
  menu_btn_ =
      make_nav("open-menu-symbolic", "Customize and Control Titan Browser");
  g_signal_connect(menu_btn_, "clicked",
                   G_CALLBACK(+[](GtkButton *, gpointer d) {
                     static_cast<BrowserWindow *>(d)->show_app_menu();
                   }),
                   this);
  gtk_box_pack_start(GTK_BOX(toolbar_), menu_btn_, FALSE, FALSE, 0);
}

void BrowserWindow::build_bookmarks_bar() {
  bookmarks_bar_ = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
  gtk_style_context_add_class(gtk_widget_get_style_context(bookmarks_bar_),
                              "titan-bookmarks-bar");
  rebuild_bookmarks_bar();
}

void BrowserWindow::rebuild_bookmarks_bar() {
  if (!bookmarks_bar_)
    return;
  GList *ch = gtk_container_get_children(GTK_CONTAINER(bookmarks_bar_));
  for (GList *it = ch; it; it = it->next)
    gtk_widget_destroy(GTK_WIDGET(it->data));
  g_list_free(ch);

  if (!bridge_.db)
    return;
  for (const auto &bm : bridge_.db->list_bookmarks("Bookmarks Bar")) {
    GtkWidget *b = gtk_button_new_with_label(bm.title.c_str());
    gtk_style_context_add_class(gtk_widget_get_style_context(b),
                                "titan-bookmark-btn");
    gtk_widget_set_tooltip_text(b, bm.url.c_str());
    struct BmData {
      BrowserWindow *win;
      std::string url;
    };
    auto *bd = new BmData{this, bm.url};
    g_signal_connect_data(
        b, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
          auto *bd = static_cast<BmData *>(d);
          if (auto *t = bd->win->active_tab())
            t->load_url(bd->url);
        }),
        bd, [](gpointer d, GClosure *) { delete static_cast<BmData *>(d); },
        static_cast<GConnectFlags>(0));
    gtk_box_pack_start(GTK_BOX(bookmarks_bar_), b, FALSE, FALSE, 0);
  }
  gtk_widget_show_all(bookmarks_bar_);
  if (!bridge_.config->show_bookmarks_bar)
    gtk_widget_hide(bookmarks_bar_);
}

void BrowserWindow::build_side_panel() {
  side_panel_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
  gtk_style_context_add_class(gtk_widget_get_style_context(side_panel_),
                              "titan-sidepanel");
  gtk_widget_set_size_request(side_panel_, 300, -1);

  GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
  GtkWidget *switcher = gtk_stack_switcher_new();
  side_stack_ = gtk_stack_new();
  gtk_stack_switcher_set_stack(GTK_STACK_SWITCHER(switcher),
                               GTK_STACK(side_stack_));

  GtkWidget *close_sp = gtk_button_new_from_icon_name("window-close-symbolic",
                                                      GTK_ICON_SIZE_MENU);
  gtk_style_context_add_class(gtk_widget_get_style_context(close_sp),
                              "titan-nav-btn");
  g_signal_connect(
      close_sp, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        gtk_widget_hide(static_cast<BrowserWindow *>(d)->side_panel_);
      }),
      this);

  gtk_box_pack_start(GTK_BOX(header), switcher, TRUE, TRUE, 0);
  gtk_box_pack_end(GTK_BOX(header), close_sp, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(side_panel_), header, FALSE, FALSE, 0);

  auto make_list_page = [&](GtkWidget *&list_out) {
    GtkWidget *sc = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sc), GTK_POLICY_NEVER,
                                   GTK_POLICY_AUTOMATIC);
    list_out = gtk_list_box_new();
    gtk_container_add(GTK_CONTAINER(sc), list_out);
    return sc;
  };

  gtk_stack_add_titled(GTK_STACK(side_stack_),
                       make_list_page(side_bookmarks_list_), "bm", "Bookmarks");
  gtk_stack_add_titled(GTK_STACK(side_stack_),
                       make_list_page(side_history_list_), "hist", "History");
  gtk_stack_add_titled(GTK_STACK(side_stack_),
                       make_list_page(side_downloads_list_), "dl", "Downloads");

  // RAM Saver & Tabs page
  GtkWidget *tabs_vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
  GtkWidget *sleep_all_btn =
      gtk_button_new_with_label("Sleep Background Tabs (Free RAM)");
  gtk_style_context_add_class(gtk_widget_get_style_context(sleep_all_btn),
                              "titan-pill-badge");
  g_signal_connect(sleep_all_btn, "clicked",
                   G_CALLBACK(+[](GtkButton *, gpointer d) {
                     auto *self = static_cast<BrowserWindow *>(d);
                     self->sleep_all_background_tabs();
                     self->refresh_side_panel();
                   }),
                   this);
  gtk_box_pack_start(GTK_BOX(tabs_vbox), sleep_all_btn, FALSE, FALSE, 2);
  gtk_box_pack_start(GTK_BOX(tabs_vbox), make_list_page(side_tabs_list_), TRUE,
                     TRUE, 0);
  gtk_stack_add_titled(GTK_STACK(side_stack_), tabs_vbox, "ram", "RAM");

  gtk_box_pack_start(GTK_BOX(side_panel_), side_stack_, TRUE, TRUE, 0);

  auto wire_url_list = [this](GtkWidget *list) {
    g_signal_connect(
        list, "row-activated",
        G_CALLBACK(+[](GtkListBox *, GtkListBoxRow *row, gpointer d) {
          auto *self = static_cast<BrowserWindow *>(d);
          const char *url = static_cast<const char *>(
              g_object_get_data(G_OBJECT(row), "url"));
          if (url && *url) {
            if (auto *t = self->active_tab())
              t->load_url(url);
          }
        }),
        this);
  };
  wire_url_list(side_bookmarks_list_);
  wire_url_list(side_history_list_);

  g_signal_connect(
      side_tabs_list_, "row-activated",
      G_CALLBACK(+[](GtkListBox *, GtkListBoxRow *row, gpointer d) {
        auto *self = static_cast<BrowserWindow *>(d);
        int tid = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "tab-id"));
        self->select_tab(tid);
      }),
      this);
}

void BrowserWindow::refresh_side_panel() {
  auto clear_list = [](GtkWidget *list) {
    GList *ch = gtk_container_get_children(GTK_CONTAINER(list));
    for (GList *it = ch; it; it = it->next)
      gtk_widget_destroy(GTK_WIDGET(it->data));
    g_list_free(ch);
  };
  auto add_simple_row = [](GtkWidget *list, const std::string &title,
                           const std::string &sub, const std::string &url,
                           int tab_id = -1) {
    GtkWidget *row = gtk_list_box_row_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(row),
                                "titan-suggestion-row");
    if (!url.empty())
      g_object_set_data_full(G_OBJECT(row), "url", g_strdup(url.c_str()),
                             g_free);
    if (tab_id >= 0)
      g_object_set_data(G_OBJECT(row), "tab-id", GINT_TO_POINTER(tab_id));

    GtkWidget *vb = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    GtkWidget *l1 = gtk_label_new(title.c_str());
    gtk_label_set_xalign(GTK_LABEL(l1), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(l1), PANGO_ELLIPSIZE_END);
    GtkWidget *l2 = gtk_label_new(sub.c_str());
    gtk_label_set_xalign(GTK_LABEL(l2), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(l2), PANGO_ELLIPSIZE_END);
    gtk_widget_set_opacity(l2, 0.65);

    gtk_box_pack_start(GTK_BOX(vb), l1, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(vb), l2, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(row), vb);
    gtk_list_box_insert(GTK_LIST_BOX(list), row, -1);
  };

  clear_list(side_bookmarks_list_);
  clear_list(side_history_list_);
  clear_list(side_downloads_list_);
  clear_list(side_tabs_list_);

  if (bridge_.db) {
    for (const auto &bm : bridge_.db->list_bookmarks()) {
      add_simple_row(side_bookmarks_list_, bm.title, bm.url, bm.url);
    }
    for (const auto &h : bridge_.db->recent_history(60)) {
      add_simple_row(side_history_list_, h.title.empty() ? h.url : h.title,
                     h.url, h.url);
    }
    for (const auto &d : bridge_.db->recent_downloads(30)) {
      add_simple_row(side_downloads_list_, d.filename,
                     d.state + " — " + d.destination, "");
    }
  }

  int sleeping_count = 0;
  for (const auto &t : tabs_) {
    if (t->is_sleeping())
      ++sleeping_count;
    std::string st = t->is_sleeping()
                         ? "Sleeping (RAM freed)"
                         : (t->id() == active_tab_id_ ? "Active" : "Loaded");
    add_simple_row(side_tabs_list_, t->title(), st + " · " + t->url(), "",
                   t->id());
  }
  add_simple_row(side_tabs_list_,
                 "Browser Shell RSS: " + std::to_string(read_process_rss_mb()) +
                     " MB",
                 std::to_string(tabs_.size()) + " tabs (" +
                     std::to_string(sleeping_count) + " sleeping)",
                 "");

  gtk_widget_show_all(side_stack_);
}

void BrowserWindow::apply_theme_and_settings() {
  ThemePalette pal = load_archtitan_theme(bridge_.config->theme_mode);
  std::string css = build_browser_css(pal, incognito_);

  if (!css_provider_) {
    css_provider_ = gtk_css_provider_new();
    gtk_style_context_add_provider_for_screen(
        gdk_screen_get_default(), GTK_STYLE_PROVIDER(css_provider_),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  }
  gtk_css_provider_load_from_data(css_provider_, css.c_str(), -1, nullptr);

  if (bridge_.adblock && content_manager_) {
    bridge_.adblock->apply_to(content_manager_,
                              bridge_.config->adblock_enabled);
  }
  if (!incognito_ && web_context_) {
    WebKitWebsiteDataManager *mgr =
        webkit_web_context_get_website_data_manager(web_context_);
    if (mgr)
      webkit_website_data_manager_set_itp_enabled(
          mgr, bridge_.config->itp_enabled ? TRUE : FALSE);
  }

  if (shield_btn_) {
    std::string lbl =
        bridge_.config->adblock_enabled
            ? ("Shield (" +
               std::to_string(bridge_.adblock ? bridge_.adblock->rule_count()
                                              : 0) +
               ")")
            : "Shield Off";
    gtk_button_set_label(GTK_BUTTON(shield_btn_), lbl.c_str());
  }

  if (bookmarks_bar_) {
    rebuild_bookmarks_bar();
  }
}

void BrowserWindow::on_lethe_status_updated(const LetheStatus &st) {
  if (!lethe_btn_)
    return;
  GtkStyleContext *sc = gtk_widget_get_style_context(lethe_btn_);
  gtk_style_context_remove_class(sc, "titan-pill-online");
  gtk_style_context_remove_class(sc, "titan-pill-fallback");

  if (st.online) {
    std::string lbl = "Lethe · " + std::to_string(st.engines.size());
    gtk_button_set_label(GTK_BUTTON(lethe_btn_), lbl.c_str());
    gtk_style_context_add_class(sc, "titan-pill-online");
    gtk_widget_set_tooltip_text(
        lethe_btn_,
        ("Lethe Metasearch Online (" + st.base_url + ", " + st.egress + ")")
            .c_str());
  } else {
    gtk_button_set_label(
        GTK_BUTTON(lethe_btn_),
        st.binary_found ? "Lethe · Offline" : "Lethe · Unavailable");
    gtk_style_context_add_class(sc, "titan-pill-fallback");
    gtk_widget_set_tooltip_text(
        lethe_btn_,
        st.binary_found
            ? "Lethe sidecar offline — searches fall back to DuckDuckGo "
              "(click for diagnostics)"
            : "Lethe binary missing from /usr/local/bin/lethe — searches "
              "fall back to DuckDuckGo (click for build instructions)");
  }

  const bool online_changed = (st.online != prev_lethe_online_);
  const bool binary_changed = (st.binary_found != prev_lethe_binary_found_);
  prev_lethe_online_ = st.online;
  prev_lethe_binary_found_ = st.binary_found;
  if (online_changed || binary_changed) {
    for (const auto &t : tabs_) {
      if (t->is_sleeping())
        continue;
      const std::string cur = t->url();
      if (cur.rfind("titan://newtab", 0) == 0 ||
          cur.rfind("titan://lethe", 0) == 0) {
        t->reload(false);
      }
    }
  }
}

void BrowserWindow::on_adblock_ready(size_t) { apply_theme_and_settings(); }

void BrowserWindow::open_tab(const std::string &url, bool switch_to,
                             bool pinned, const std::string &group_id) {
  int id = next_tab_id_++;
  BrowserTabCallbacks cb;
  cb.on_state_changed = [this](int tid) {
    rebuild_tab_bar();
    if (tid == active_tab_id_)
      sync_ui_to_active_tab();
  };
  cb.on_page_committed = [this](int, const std::string &u,
                                const std::string &title) {
    if (!incognito_ && bridge_.db) {
      bridge_.db->record_visit(u, title);
    }
  };
  cb.on_open_new_tab = [this](const std::string &target, bool sw) {
    open_tab(target, sw);
  };
  cb.on_fullscreen_changed = [this](bool fs) {
    is_fullscreen_ = fs;
    if (fs) {
      gtk_widget_hide(chrome_vbox_);
      gtk_widget_hide(side_panel_);
      gtk_window_fullscreen(GTK_WINDOW(window_));
    } else {
      gtk_window_unfullscreen(GTK_WINDOW(window_));
      gtk_widget_show(chrome_vbox_);
    }
  };
  cb.is_lethe_online = [this]() {
    return bridge_.lethe && bridge_.lethe->is_online();
  };
  cb.on_lethe_requested = [this]() {
    if (bridge_.lethe)
      bridge_.lethe->probe_now();
  };

  auto tab = std::make_unique<BrowserTab>(id, web_context_, content_manager_,
                                          webkit_settings_, bridge_.config,
                                          std::move(cb));
  tab->pinned = pinned;
  tab->group_id = group_id;

  std::string stack_name = "tab-" + std::to_string(id);
  gtk_stack_add_named(GTK_STACK(tab_stack_), tab->widget(), stack_name.c_str());

  std::string target = url.empty() ? "titan://newtab" : url;
  tab->load_url(target);

  tabs_.push_back(std::move(tab));
  if (pinned) {
    std::stable_partition(tabs_.begin(), tabs_.end(),
                          [](const auto &ptr) { return ptr->pinned; });
  }

  if (switch_to || active_tab_id_ < 0) {
    select_tab(id);
  } else {
    rebuild_tab_bar();
  }
}

BrowserTab *BrowserWindow::find_tab(int id) {
  for (auto &t : tabs_) {
    if (t->id() == id)
      return t.get();
  }
  return nullptr;
}

BrowserTab *BrowserWindow::active_tab() { return find_tab(active_tab_id_); }

int BrowserWindow::active_tab_index() const {
  for (size_t i = 0; i < tabs_.size(); ++i) {
    if (tabs_[i]->id() == active_tab_id_)
      return static_cast<int>(i);
  }
  return -1;
}

void BrowserWindow::select_tab(int id) {
  auto *t = find_tab(id);
  if (!t)
    return;
  active_tab_id_ = id;
  t->wake_tab();

  std::string stack_name = "tab-" + std::to_string(id);
  gtk_stack_set_visible_child_name(GTK_STACK(tab_stack_), stack_name.c_str());

  rebuild_tab_bar();
  sync_ui_to_active_tab();
}

void BrowserWindow::close_tab(int id) {
  int idx = -1;
  for (size_t i = 0; i < tabs_.size(); ++i) {
    if (tabs_[i]->id() == id) {
      idx = static_cast<int>(i);
      break;
    }
  }
  if (idx < 0)
    return;

  auto &t = tabs_[idx];
  if (!incognito_ && !t->url().empty() && t->url() != "titan://newtab") {
    closed_tabs_.push_back(
        ClosedTabRecord{t->url(), t->title(), t->pinned, t->group_id});
    if (closed_tabs_.size() > 25)
      closed_tabs_.erase(closed_tabs_.begin());
  }

  gtk_container_remove(GTK_CONTAINER(tab_stack_), t->widget());
  tabs_.erase(tabs_.begin() + idx);

  if (tabs_.empty()) {
    gtk_window_close(GTK_WINDOW(window_));
    return;
  }

  if (active_tab_id_ == id) {
    int next_idx = std::min(idx, static_cast<int>(tabs_.size()) - 1);
    select_tab(tabs_[next_idx]->id());
  } else {
    rebuild_tab_bar();
  }
}

void BrowserWindow::reopen_closed_tab() {
  if (closed_tabs_.empty())
    return;
  auto rec = closed_tabs_.back();
  closed_tabs_.pop_back();
  open_tab(rec.url, true, rec.pinned, rec.group_id);
}

void BrowserWindow::sync_ui_to_active_tab() {
  auto *t = active_tab();
  if (!t)
    return;

  const std::string u = t->url();
  const std::string title = t->title();

  omnibox_->set_url(u);
  omnibox_->set_zoom_level(t->zoom());
  omnibox_->set_bookmarked(bridge_.db ? bridge_.db->is_bookmarked(u) : false);

  gtk_widget_set_sensitive(back_btn_, t->can_go_back());
  gtk_widget_set_sensitive(fwd_btn_, t->can_go_forward());

  const char *ricon =
      t->is_loading() ? "process-stop-symbolic" : "view-refresh-symbolic";
  gtk_button_set_image(GTK_BUTTON(reload_btn_),
                       gtk_image_new_from_icon_name(ricon, GTK_ICON_SIZE_MENU));

  std::string win_title =
      (title.empty() ? "Titan Browser" : title + " — Titan Browser");
  if (incognito_)
    win_title += " (Incognito)";
  gtk_window_set_title(GTK_WINDOW(window_), win_title.c_str());
}

void BrowserWindow::rebuild_tab_bar() {
  std::vector<TabVisualInfo> list;
  list.reserve(tabs_.size());
  for (const auto &t : tabs_) {
    list.push_back(TabVisualInfo{
        t->id(),
        t->title().empty() ? "New Tab" : t->title(),
        t->url(),
        t->is_loading(),
        t->pinned,
        t->is_playing_audio(),
        t->is_muted(),
        t->is_sleeping(),
        t->group_id,
        t->favicon(),
    });
  }
  tab_bar_->rebuild(list, groups_, active_tab_id_);
}

void BrowserWindow::save_session() {
  if (incognito_ || !bridge_.db || !bridge_.config->restore_session)
    return;
  std::unordered_map<std::string, TabGroup> gmap;
  for (const auto &g : groups_)
    gmap[g.id] = g;

  std::vector<SessionTab> stabs;
  for (const auto &t : tabs_) {
    SessionTab s;
    s.url = t->url();
    s.title = t->title();
    s.pinned = t->pinned;
    if (!t->group_id.empty() && gmap.count(t->group_id)) {
      s.group_name = gmap[t->group_id].name;
      s.group_color = gmap[t->group_id].color;
    }
    stabs.push_back(std::move(s));
  }
  bridge_.db->save_session(stabs, std::max(0, active_tab_index()));
}

void BrowserWindow::show_history_popup(GtkWidget *anchor, bool forward) {
  auto *t = active_tab();
  if (!t)
    return;
  WebKitBackForwardList *bfl =
      webkit_web_view_get_back_forward_list(t->web_view());
  GList *items =
      forward ? webkit_back_forward_list_get_forward_list_with_limit(bfl, 15)
              : webkit_back_forward_list_get_back_list_with_limit(bfl, 15);
  if (!items)
    return;

  GtkWidget *menu = gtk_menu_new();
  for (GList *it = items; it; it = it->next) {
    auto *item = WEBKIT_BACK_FORWARD_LIST_ITEM(it->data);
    const char *title = webkit_back_forward_list_item_get_title(item);
    const char *uri = webkit_back_forward_list_item_get_uri(item);
    GtkWidget *mi = gtk_menu_item_new_with_label(
        (title && *title) ? title : (uri ? uri : "Page"));
    struct JumpData {
      WebKitWebView *view;
      WebKitBackForwardListItem *item;
    };
    auto *jd = new JumpData{t->web_view(),
                            WEBKIT_BACK_FORWARD_LIST_ITEM(g_object_ref(item))};
    g_signal_connect_data(
        mi, "activate", G_CALLBACK(+[](GtkMenuItem *, gpointer d) {
          auto *jd = static_cast<JumpData *>(d);
          webkit_web_view_go_to_back_forward_list_item(jd->view, jd->item);
        }),
        jd,
        [](gpointer d, GClosure *) {
          auto *jd = static_cast<JumpData *>(d);
          g_object_unref(jd->item);
          delete jd;
        },
        static_cast<GConnectFlags>(0));
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), mi);
  }
  g_list_free(items);
  gtk_widget_show_all(menu);
  gtk_menu_popup_at_widget(GTK_MENU(menu), anchor, GDK_GRAVITY_SOUTH_WEST,
                           GDK_GRAVITY_NORTH_WEST, nullptr);
}

void BrowserWindow::show_shield_popover() {
  GtkWidget *pop = gtk_popover_new(shield_btn_);
  gtk_style_context_add_class(gtk_widget_get_style_context(pop),
                              "titan-popover");

  GtkWidget *vb = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
  gtk_container_set_border_width(GTK_CONTAINER(vb), 12);

  GtkWidget *hdr = gtk_label_new(nullptr);
  gtk_label_set_markup(GTK_LABEL(hdr),
                       "<b>Titan Shield — Native DFA Adblock</b>");
  gtk_label_set_xalign(GTK_LABEL(hdr), 0.0f);
  gtk_box_pack_start(GTK_BOX(vb), hdr, FALSE, FALSE, 0);

  std::string stats =
      "Compiled WebKit DFA rules: " +
      std::to_string(bridge_.adblock ? bridge_.adblock->rule_count() : 0) +
      "\nSynced with Lethe lethe-adblock list";
  GtkWidget *info = gtk_label_new(stats.c_str());
  gtk_label_set_xalign(GTK_LABEL(info), 0.0f);
  gtk_widget_set_opacity(info, 0.8);
  gtk_box_pack_start(GTK_BOX(vb), info, FALSE, FALSE, 0);

  auto make_toggle = [&](const char *label, bool initial,
                         std::function<void(bool)> fn) {
    GtkWidget *chk = gtk_check_button_new_with_label(label);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(chk),
                                 initial ? TRUE : FALSE);
    auto *heap_fn = new std::function<void(bool)>(std::move(fn));
    g_signal_connect_data(
        chk, "toggled", G_CALLBACK(+[](GtkToggleButton *b, gpointer d) {
          (*static_cast<std::function<void(bool)> *>(d))(
              gtk_toggle_button_get_active(b) != FALSE);
        }),
        heap_fn,
        [](gpointer d, GClosure *) {
          delete static_cast<std::function<void(bool)> *>(d);
        },
        static_cast<GConnectFlags>(0));
    gtk_box_pack_start(GTK_BOX(vb), chk, FALSE, FALSE, 0);
  };

  make_toggle("Block Ads & Trackers (DFA Filter)",
              bridge_.config->adblock_enabled, [this](bool v) {
                bridge_.config->adblock_enabled = v;
                bridge_.config->save();
                apply_theme_and_settings();
                if (auto *t = active_tab())
                  t->reload(false);
              });
  make_toggle("Strip Tracking URL Params (utm_*, fbclid)",
              bridge_.config->strip_trackers, [this](bool v) {
                bridge_.config->strip_trackers = v;
                bridge_.config->save();
              });
  make_toggle("Intelligent Tracking Prevention (ITP)",
              bridge_.config->itp_enabled, [this](bool v) {
                bridge_.config->itp_enabled = v;
                bridge_.config->save();
                apply_theme_and_settings();
              });

  gtk_container_add(GTK_CONTAINER(pop), vb);
  g_signal_connect(pop, "closed", G_CALLBACK(+[](GtkPopover *p, gpointer) {
                     gtk_widget_destroy(GTK_WIDGET(p));
                   }),
                   nullptr);
  gtk_widget_show_all(pop);
  gtk_popover_popup(GTK_POPOVER(pop));
}

void BrowserWindow::show_lethe_popover() {
  if (bridge_.lethe)
    bridge_.lethe->probe_now();
  const auto st = bridge_.lethe ? bridge_.lethe->status() : LetheStatus{};

  GtkWidget *pop = gtk_popover_new(lethe_btn_);
  gtk_style_context_add_class(gtk_widget_get_style_context(pop),
                              "titan-popover");

  GtkWidget *vb = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
  gtk_container_set_border_width(GTK_CONTAINER(vb), 12);

  GtkWidget *hdr = gtk_label_new(nullptr);
  std::string htxt = st.online ? "<b>Lethe Metasearch — Online</b>"
                               : "<b>Lethe Metasearch — Offline (Fallback)</b>";
  gtk_label_set_markup(GTK_LABEL(hdr), htxt.c_str());
  gtk_label_set_xalign(GTK_LABEL(hdr), 0.0f);
  gtk_box_pack_start(GTK_BOX(vb), hdr, FALSE, FALSE, 0);

  std::ostringstream detail;
  detail << "Endpoint: " << st.base_url << "\n";
  if (st.online) {
    detail << "Egress: " << st.egress << "\n";
    detail << "Engines (" << st.engines.size() << "): ";
    for (size_t i = 0; i < st.engines.size(); ++i) {
      if (i > 0)
        detail << ", ";
      detail << st.engines[i];
    }
    detail << "\nCache: " << (st.cache_bytes / 1024) << " KB ("
           << st.cache_entries << " entries)";
  } else {
    detail << "Searches automatically fall back to DuckDuckGo.\n"
           << (st.binary_found ? "Lethe binary found — retrying connection."
                               : "Build Lethe (`cargo build --release`) and "
                                 "install to /usr/local/bin/lethe.");
  }

  GtkWidget *info = gtk_label_new(detail.str().c_str());
  gtk_label_set_xalign(GTK_LABEL(info), 0.0f);
  gtk_label_set_line_wrap(GTK_LABEL(info), TRUE);
  gtk_label_set_max_width_chars(GTK_LABEL(info), 44);
  gtk_widget_set_opacity(info, 0.85);
  gtk_box_pack_start(GTK_BOX(vb), info, FALSE, FALSE, 2);

  GtkWidget *open_btn = gtk_button_new_with_label("Open Lethe Dashboard");
  gtk_style_context_add_class(gtk_widget_get_style_context(open_btn),
                              "titan-menu-item");
  g_signal_connect(
      open_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *self = static_cast<BrowserWindow *>(d);
        self->open_tab(self->bridge_.lethe && self->bridge_.lethe->is_online()
                           ? self->bridge_.lethe->base_url() + "/"
                           : "titan://lethe",
                       true);
      }),
      this);
  gtk_box_pack_start(GTK_BOX(vb), open_btn, FALSE, FALSE, 0);

  gtk_container_add(GTK_CONTAINER(pop), vb);
  g_signal_connect(pop, "closed", G_CALLBACK(+[](GtkPopover *p, gpointer) {
                     gtk_widget_destroy(GTK_WIDGET(p));
                   }),
                   nullptr);
  gtk_widget_show_all(pop);
  gtk_popover_popup(GTK_POPOVER(pop));
}

void BrowserWindow::show_downloads_popover() {
  GtkWidget *pop = gtk_popover_new(dl_btn_);
  gtk_style_context_add_class(gtk_widget_get_style_context(pop),
                              "titan-popover");
  gtk_widget_set_size_request(pop, 320, -1);

  GtkWidget *vb = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
  gtk_container_set_border_width(GTK_CONTAINER(vb), 10);

  GtkWidget *hdr = gtk_label_new(nullptr);
  gtk_label_set_markup(GTK_LABEL(hdr), "<b>Downloads</b>");
  gtk_label_set_xalign(GTK_LABEL(hdr), 0.0f);
  gtk_box_pack_start(GTK_BOX(vb), hdr, FALSE, FALSE, 0);

  if (active_downloads_.empty()) {
    GtkWidget *empty = gtk_label_new("No downloads in this session.");
    gtk_label_set_xalign(GTK_LABEL(empty), 0.0f);
    gtk_widget_set_opacity(empty, 0.7);
    gtk_box_pack_start(GTK_BOX(vb), empty, FALSE, FALSE, 4);
  } else {
    for (auto it = active_downloads_.rbegin(); it != active_downloads_.rend();
         ++it) {
      GtkWidget *row = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
      std::string txt = it->filename + " (" + it->state + " · " +
                        std::to_string(static_cast<int>(it->progress * 100.0)) +
                        "%)";
      GtkWidget *lbl = gtk_label_new(txt.c_str());
      gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
      gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
      gtk_box_pack_start(GTK_BOX(row), lbl, FALSE, FALSE, 0);

      if (it->state == "active" && it->handle) {
        GtkWidget *pb = gtk_progress_bar_new();
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(pb), it->progress);
        gtk_box_pack_start(GTK_BOX(row), pb, FALSE, FALSE, 0);
      }
      gtk_box_pack_start(GTK_BOX(vb), row, FALSE, FALSE, 2);
    }
  }

  GtkWidget *all_btn = gtk_button_new_with_label("Open Full Downloads Page");
  gtk_style_context_add_class(gtk_widget_get_style_context(all_btn),
                              "titan-menu-item");
  g_signal_connect(all_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
                     static_cast<BrowserWindow *>(d)->open_tab(
                         "titan://downloads", true);
                   }),
                   this);
  gtk_box_pack_start(GTK_BOX(vb), all_btn, FALSE, FALSE, 2);

  gtk_container_add(GTK_CONTAINER(pop), vb);
  g_signal_connect(pop, "closed", G_CALLBACK(+[](GtkPopover *p, gpointer) {
                     gtk_widget_destroy(GTK_WIDGET(p));
                   }),
                   nullptr);
  gtk_widget_show_all(pop);
  gtk_popover_popup(GTK_POPOVER(pop));
}

void BrowserWindow::show_app_menu() {
  GtkWidget *pop = gtk_popover_new(menu_btn_);
  gtk_style_context_add_class(gtk_widget_get_style_context(pop),
                              "titan-popover");
  gtk_widget_set_size_request(pop, 250, -1);

  GtkWidget *vb = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
  gtk_container_set_border_width(GTK_CONTAINER(vb), 6);

  auto add_btn = [&](const char *label, std::function<void()> fn) {
    GtkWidget *b = gtk_button_new_with_label(label);
    gtk_style_context_add_class(gtk_widget_get_style_context(b),
                                "titan-menu-item");
    gtk_widget_set_halign(b, GTK_ALIGN_FILL);
    if (GtkWidget *ch = gtk_bin_get_child(GTK_BIN(b)); GTK_IS_LABEL(ch)) {
      gtk_label_set_xalign(GTK_LABEL(ch), 0.0f);
    }
    struct MenuAct {
      GtkWidget *pop;
      std::function<void()> fn;
    };
    auto *ma = new MenuAct{pop, std::move(fn)};
    g_signal_connect_data(
        b, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
          auto *ma = static_cast<MenuAct *>(d);
          gtk_popover_popdown(GTK_POPOVER(ma->pop));
          if (ma->fn)
            ma->fn();
        }),
        ma, [](gpointer d, GClosure *) { delete static_cast<MenuAct *>(d); },
        static_cast<GConnectFlags>(0));
    gtk_box_pack_start(GTK_BOX(vb), b, FALSE, FALSE, 0);
  };

  auto add_sep = [&]() {
    gtk_box_pack_start(GTK_BOX(vb),
                       gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE,
                       FALSE, 4);
  };

  add_btn("New Tab   (Ctrl+T)", [this]() { open_tab("titan://newtab", true); });
  add_btn("New Window   (Ctrl+N)", [this]() {
    if (bridge_.on_new_window)
      bridge_.on_new_window(false, bridge_.config->homepage);
  });
  add_btn("New Incognito Window   (Ctrl+Shift+N)", [this]() {
    if (bridge_.on_new_window)
      bridge_.on_new_window(true, "titan://newtab");
  });
  add_btn("Reopen Closed Tab   (Ctrl+Shift+T)",
          [this]() { reopen_closed_tab(); });
  add_sep();

  // Chrome-style inline Zoom controls
  GtkWidget *zbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
  GtkWidget *zlbl = gtk_label_new("Zoom");
  gtk_label_set_xalign(GTK_LABEL(zlbl), 0.0f);
  gtk_widget_set_hexpand(zlbl, TRUE);
  GtkWidget *zminus = gtk_button_new_with_label("−");
  GtkWidget *zreset = gtk_button_new_with_label(
      (std::to_string(static_cast<int>(
           std::round((active_tab() ? active_tab()->zoom() : 1.0) * 100.0))) +
       "%")
          .c_str());
  GtkWidget *zplus = gtk_button_new_with_label("+");
  gtk_style_context_add_class(gtk_widget_get_style_context(zminus),
                              "titan-pill-badge");
  gtk_style_context_add_class(gtk_widget_get_style_context(zreset),
                              "titan-pill-badge");
  gtk_style_context_add_class(gtk_widget_get_style_context(zplus),
                              "titan-pill-badge");
  g_signal_connect(zminus, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
                     if (auto *t =
                             static_cast<BrowserWindow *>(d)->active_tab())
                       t->set_zoom(t->zoom() - 0.1);
                   }),
                   this);
  g_signal_connect(zreset, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
                     if (auto *t =
                             static_cast<BrowserWindow *>(d)->active_tab())
                       t->set_zoom(1.0);
                   }),
                   this);
  g_signal_connect(zplus, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
                     if (auto *t =
                             static_cast<BrowserWindow *>(d)->active_tab())
                       t->set_zoom(t->zoom() + 0.1);
                   }),
                   this);
  gtk_box_pack_start(GTK_BOX(zbox), zlbl, TRUE, TRUE, 8);
  gtk_box_pack_start(GTK_BOX(zbox), zminus, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(zbox), zreset, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(zbox), zplus, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(vb), zbox, FALSE, FALSE, 2);
  add_sep();

  add_btn("History   (Ctrl+H)",
          [this]() { open_tab("titan://history", true); });
  add_btn("Bookmarks   (Ctrl+Shift+O)",
          [this]() { open_tab("titan://bookmarks", true); });
  add_btn("Downloads   (Ctrl+J)",
          [this]() { open_tab("titan://downloads", true); });
  add_btn("Toggle Bookmarks Bar   (Ctrl+Shift+B)", [this]() {
    bridge_.config->show_bookmarks_bar = !bridge_.config->show_bookmarks_bar;
    bridge_.config->save();
    if (bridge_.config->show_bookmarks_bar)
      gtk_widget_show_all(bookmarks_bar_);
    else
      gtk_widget_hide(bookmarks_bar_);
  });
  add_sep();

  add_btn("Find in Page   (Ctrl+F)", [this]() {
    if (auto *t = active_tab())
      t->show_find_bar();
  });
  add_btn("Print / Save as PDF   (Ctrl+P)", [this]() {
    if (auto *t = active_tab())
      t->print_page();
  });
  add_btn("Developer Tools (Inspector)   (F12)", [this]() {
    if (auto *t = active_tab())
      t->toggle_inspector();
  });
  add_btn("Sleep Background Tabs (Free RAM)",
          [this]() { sleep_all_background_tabs(); });
  add_sep();

  add_btn("Lethe Metasearch Status",
          [this]() { open_tab("titan://lethe", true); });
  add_btn("Settings   (Ctrl+,)",
          [this]() { open_tab("titan://settings", true); });
  add_btn("Quit", [this]() { gtk_window_close(GTK_WINDOW(window_)); });

  gtk_container_add(GTK_CONTAINER(pop), vb);
  g_signal_connect(pop, "closed", G_CALLBACK(+[](GtkPopover *p, gpointer) {
                     gtk_widget_destroy(GTK_WIDGET(p));
                   }),
                   nullptr);
  gtk_widget_show_all(pop);
  gtk_popover_popup(GTK_POPOVER(pop));
}

void BrowserWindow::handle_download_started(WebKitDownload *download) {
  auto on_decide_dest = +[](WebKitDownload *dl, const gchar *suggested,
                            gpointer d) -> gboolean {
    auto *self = static_cast<BrowserWindow *>(d);
    fs::path dir = self->bridge_.config->download_dir;
    try {
      fs::create_directories(dir);
    } catch (...) {
    }
    std::string fname =
        (suggested && *suggested) ? suggested : "download.bin";
    fs::path dest = dir / fname;
    int n = 1;
    while (fs::exists(dest)) {
      dest = dir /
             (fs::path(fname).stem().string() + " (" + std::to_string(n++) +
              ")" + fs::path(fname).extension().string());
    }
    std::string uri = "file://" + dest.string();
    webkit_download_set_destination(dl, uri.c_str());

    ActiveDownload rec;
    rec.filename = dest.filename().string();
    rec.destination = dest.string();
    rec.handle = dl;
    WebKitURIRequest *req = webkit_download_get_request(dl);
    std::string src_url = (req && webkit_uri_request_get_uri(req))
                              ? webkit_uri_request_get_uri(req)
                              : "";
    if (!self->incognito_ && self->bridge_.db) {
      rec.db_id = self->bridge_.db->add_download(src_url, rec.destination,
                                                 rec.filename);
    }
    self->active_downloads_.push_back(std::move(rec));
    size_t idx = self->active_downloads_.size() - 1;

    struct DlRef {
      BrowserWindow *win;
      size_t idx;
    };
    auto *ref = new DlRef{self, idx};
    auto on_progress = +[](WebKitDownload *d2, GParamSpec *, gpointer p) {
      auto *r = static_cast<DlRef *>(p);
      if (r->idx < r->win->active_downloads_.size()) {
        r->win->active_downloads_[r->idx].progress =
            webkit_download_get_estimated_progress(d2);
      }
    };
    auto on_finished = +[](WebKitDownload *d2, gpointer p) {
      auto *r = static_cast<DlRef *>(p);
      if (r->idx < r->win->active_downloads_.size()) {
        auto &ad = r->win->active_downloads_[r->idx];
        if (ad.state == "active")
          ad.state = "completed";
        ad.progress = 1.0;
        ad.handle = nullptr;
        if (r->win->bridge_.db && ad.db_id >= 0) {
          r->win->bridge_.db->update_download(
              ad.db_id,
              static_cast<int64_t>(
                  webkit_download_get_received_data_length(d2)),
              ad.state);
        }
      }
      delete r;
    };
    auto on_failed = +[](WebKitDownload *, GError *, gpointer p) {
      auto *r = static_cast<DlRef *>(p);
      if (r->idx < r->win->active_downloads_.size()) {
        r->win->active_downloads_[r->idx].state = "failed";
      }
    };
    g_signal_connect(dl, "notify::estimated-progress", G_CALLBACK(on_progress),
                     ref);
    g_signal_connect(dl, "finished", G_CALLBACK(on_finished), ref);
    g_signal_connect(dl, "failed", G_CALLBACK(on_failed), ref);
    return TRUE;
  };
  g_signal_connect(download, "decide-destination", G_CALLBACK(on_decide_dest),
                   this);
}

void BrowserWindow::check_idle_tabs_for_sleep() {
  if (bridge_.config->tab_sleep_minutes <= 0)
    return;
  const auto now = std::chrono::steady_clock::now();
  const auto threshold =
      std::chrono::minutes(bridge_.config->tab_sleep_minutes);
  bool slept_any = false;
  for (auto &t : tabs_) {
    if (t->id() == active_tab_id_ || t->pinned || t->is_sleeping() ||
        t->is_playing_audio()) {
      continue;
    }
    if (t->url().rfind("titan://", 0) == 0)
      continue;
    if (now - t->last_active() >= threshold) {
      t->sleep_tab();
      slept_any = true;
    }
  }
  if (slept_any)
    rebuild_tab_bar();
}

void BrowserWindow::sleep_all_background_tabs() {
  for (auto &t : tabs_) {
    if (t->id() != active_tab_id_ && !t->is_sleeping() &&
        !t->is_playing_audio()) {
      t->sleep_tab();
    }
  }
  rebuild_tab_bar();
}

void BrowserWindow::clear_browsing_data() {
  if (!web_context_)
    return;
  WebKitWebsiteDataManager *mgr =
      webkit_web_context_get_website_data_manager(web_context_);
  if (mgr) {
    webkit_website_data_manager_clear(mgr, WEBKIT_WEBSITE_DATA_ALL, 0, nullptr,
                                      nullptr, nullptr);
  }
}

void BrowserWindow::toggle_fullscreen() {
  is_fullscreen_ = !is_fullscreen_;
  if (is_fullscreen_) {
    gtk_widget_hide(chrome_vbox_);
    gtk_widget_hide(side_panel_);
    gtk_window_fullscreen(GTK_WINDOW(window_));
  } else {
    gtk_window_unfullscreen(GTK_WINDOW(window_));
    gtk_widget_show(chrome_vbox_);
  }
}

gboolean BrowserWindow::handle_key_press(GdkEventKey *ev) {
  const bool ctrl = (ev->state & GDK_CONTROL_MASK) != 0;
  const bool shift = (ev->state & GDK_SHIFT_MASK) != 0;
  const bool alt = (ev->state & GDK_MOD1_MASK) != 0;
  const guint key = gdk_keyval_to_lower(ev->keyval);

  if (ev->keyval == GDK_KEY_F11) {
    toggle_fullscreen();
    return TRUE;
  }
  if (ev->keyval == GDK_KEY_F12 || (ctrl && shift && key == GDK_KEY_i)) {
    if (auto *t = active_tab())
      t->toggle_inspector();
    return TRUE;
  }
  if (ev->keyval == GDK_KEY_F5) {
    if (auto *t = active_tab())
      t->reload(ctrl || shift);
    return TRUE;
  }
  if (ev->keyval == GDK_KEY_F6 || (alt && key == GDK_KEY_d)) {
    omnibox_->focus_and_select();
    return TRUE;
  }
  if (alt && ev->keyval == GDK_KEY_Left) {
    if (auto *t = active_tab())
      t->go_back();
    return TRUE;
  }
  if (alt && ev->keyval == GDK_KEY_Right) {
    if (auto *t = active_tab())
      t->go_forward();
    return TRUE;
  }
  if (alt && ev->keyval == GDK_KEY_Home) {
    if (auto *t = active_tab())
      t->load_url(bridge_.config->homepage);
    return TRUE;
  }

  if (ctrl) {
    if (shift && key == GDK_KEY_t) {
      reopen_closed_tab();
      return TRUE;
    }
    if (shift && key == GDK_KEY_n) {
      if (bridge_.on_new_window)
        bridge_.on_new_window(true, "titan://newtab");
      return TRUE;
    }
    if (shift && key == GDK_KEY_b) {
      bridge_.config->show_bookmarks_bar = !bridge_.config->show_bookmarks_bar;
      bridge_.config->save();
      if (bridge_.config->show_bookmarks_bar)
        gtk_widget_show_all(bookmarks_bar_);
      else
        gtk_widget_hide(bookmarks_bar_);
      return TRUE;
    }
    if (shift && key == GDK_KEY_o) {
      open_tab("titan://bookmarks", true);
      return TRUE;
    }
    if (shift && key == GDK_KEY_a) {
      std::vector<TabVisualInfo> list;
      for (const auto &t : tabs_) {
        list.push_back(
            TabVisualInfo{t->id(), t->title(), t->url(), t->is_loading(),
                          t->pinned, t->is_playing_audio(), t->is_muted(),
                          t->is_sleeping(), t->group_id, t->favicon()});
      }
      tab_bar_->show_tab_search_popover(list);
      return TRUE;
    }
    if (shift && key == GDK_KEY_r) {
      if (auto *t = active_tab())
        t->reload(true);
      return TRUE;
    }
    if (shift && key == GDK_KEY_g) {
      if (auto *t = active_tab())
        t->find_previous();
      return TRUE;
    }

    if (key == GDK_KEY_t) {
      open_tab("titan://newtab", true);
      return TRUE;
    }
    if (key == GDK_KEY_w) {
      close_tab(active_tab_id_);
      return TRUE;
    }
    if (key == GDK_KEY_n) {
      if (bridge_.on_new_window)
        bridge_.on_new_window(false, bridge_.config->homepage);
      return TRUE;
    }
    if (key == GDK_KEY_l) {
      omnibox_->focus_and_select();
      return TRUE;
    }
    if (key == GDK_KEY_k) {
      omnibox_->focus_for_search();
      return TRUE;
    }
    if (key == GDK_KEY_r) {
      if (auto *t = active_tab())
        t->reload(false);
      return TRUE;
    }
    if (key == GDK_KEY_f) {
      if (auto *t = active_tab())
        t->show_find_bar();
      return TRUE;
    }
    if (key == GDK_KEY_g) {
      if (auto *t = active_tab())
        t->find_next();
      return TRUE;
    }
    if (key == GDK_KEY_h) {
      open_tab("titan://history", true);
      return TRUE;
    }
    if (key == GDK_KEY_j) {
      open_tab("titan://downloads", true);
      return TRUE;
    }
    if (key == GDK_KEY_comma) {
      open_tab("titan://settings", true);
      return TRUE;
    }
    if (key == GDK_KEY_p) {
      if (auto *t = active_tab())
        t->print_page();
      return TRUE;
    }
    if (key == GDK_KEY_d) {
      auto *t = active_tab();
      if (t && bridge_.db && t->url().rfind("titan://", 0) != 0) {
        if (bridge_.db->is_bookmarked(t->url()))
          bridge_.db->remove_bookmark_by_url(t->url());
        else
          bridge_.db->add_bookmark(t->url(), t->title(), "Bookmarks Bar");
        omnibox_->set_bookmarked(bridge_.db->is_bookmarked(t->url()));
        rebuild_bookmarks_bar();
      }
      return TRUE;
    }
    if (key == GDK_KEY_plus || key == GDK_KEY_equal || key == GDK_KEY_KP_Add) {
      if (auto *t = active_tab())
        t->set_zoom(t->zoom() + 0.1);
      return TRUE;
    }
    if (key == GDK_KEY_minus || key == GDK_KEY_KP_Subtract) {
      if (auto *t = active_tab())
        t->set_zoom(t->zoom() - 0.1);
      return TRUE;
    }
    if (key == GDK_KEY_0 || key == GDK_KEY_KP_0) {
      if (auto *t = active_tab())
        t->set_zoom(1.0);
      return TRUE;
    }
    if (ev->keyval == GDK_KEY_Tab || ev->keyval == GDK_KEY_ISO_Left_Tab) {
      if (tabs_.size() > 1) {
        int idx = active_tab_index();
        int next = shift ? (idx - 1 + static_cast<int>(tabs_.size())) %
                               static_cast<int>(tabs_.size())
                         : (idx + 1) % static_cast<int>(tabs_.size());
        select_tab(tabs_[next]->id());
      }
      return TRUE;
    }
    if (key >= GDK_KEY_1 && key <= GDK_KEY_9) {
      int n = static_cast<int>(key - GDK_KEY_1);
      if (key == GDK_KEY_9 && !tabs_.empty()) {
        select_tab(tabs_.back()->id());
      } else if (n < static_cast<int>(tabs_.size())) {
        select_tab(tabs_[n]->id());
      }
      return TRUE;
    }
  }

  return FALSE;
}

} // namespace titan
