#pragma once

#include "adblock.h"
#include "app_config.h"
#include "browser_tab.h"
#include "database.h"
#include "internal_pages.h"
#include "lethe_manager.h"
#include "omnibox.h"
#include "tab_bar.h"

#include <functional>
#include <gtk/gtk.h>
#include <memory>
#include <string>
#include <vector>
#include <webkit2/webkit2.h>

namespace titan {

struct ActiveDownload {
    int64_t db_id = -1;
    std::string filename;
    std::string destination;
    double progress = 0.0;
    std::string state = "active"; // active | completed | cancelled | failed
    WebKitDownload* handle = nullptr;
};

struct ClosedTabRecord {
    std::string url;
    std::string title;
    bool pinned = false;
    std::string group_id;
};

struct WindowAppBridge {
    BrowserConfig* config = nullptr;
    Database* db = nullptr;
    LetheManager* lethe = nullptr;
    AdblockEngine* adblock = nullptr;
    std::function<void(bool incognito, const std::string& initial_url)> on_new_window;
};

class BrowserWindow {
public:
    BrowserWindow(GtkApplication* app, bool incognito, WindowAppBridge bridge,
                  const std::vector<std::string>& initial_urls = {});
    ~BrowserWindow();

    GtkWidget* window() const { return window_; }
    void open_tab(const std::string& url, bool switch_to = true,
                  bool pinned = false, const std::string& group_id = "");
    void apply_theme_and_settings();
    void on_lethe_status_updated(const LetheStatus& status);
    void on_adblock_ready(size_t rule_count);

private:
    GtkApplication* app_ = nullptr;
    bool incognito_ = false;
    WindowAppBridge bridge_;

    WebKitWebContext* web_context_ = nullptr;
    WebKitUserContentManager* content_manager_ = nullptr;
    WebKitSettings* webkit_settings_ = nullptr;
    InternalPageContext internal_ctx_;

    GtkWidget* window_ = nullptr;
    GtkWidget* chrome_vbox_ = nullptr;
    GtkWidget* toolbar_ = nullptr;
    GtkWidget* bookmarks_bar_ = nullptr;
    GtkWidget* main_paned_ = nullptr;
    GtkWidget* tab_stack_ = nullptr;
    GtkWidget* side_panel_ = nullptr;
    GtkWidget* side_stack_ = nullptr;
    GtkWidget* side_bookmarks_list_ = nullptr;
    GtkWidget* side_history_list_ = nullptr;
    GtkWidget* side_downloads_list_ = nullptr;
    GtkWidget* side_tabs_list_ = nullptr;

    GtkWidget* back_btn_ = nullptr;
    GtkWidget* fwd_btn_ = nullptr;
    GtkWidget* reload_btn_ = nullptr;
    GtkWidget* shield_btn_ = nullptr;
    GtkWidget* lethe_btn_ = nullptr;
    GtkWidget* dl_btn_ = nullptr;
    GtkWidget* side_btn_ = nullptr;
    GtkWidget* menu_btn_ = nullptr;

    GtkCssProvider* css_provider_ = nullptr;
    GFileMonitor* theme_monitor_ = nullptr;
    std::unique_ptr<TabBar> tab_bar_;
    std::unique_ptr<Omnibox> omnibox_;

    std::vector<std::unique_ptr<BrowserTab>> tabs_;
    std::vector<TabGroup> groups_;
    std::vector<ClosedTabRecord> closed_tabs_;
    std::vector<ActiveDownload> active_downloads_;

    int next_tab_id_ = 1;
    int active_tab_id_ = -1;
    bool is_fullscreen_ = false;
    bool prev_lethe_online_ = false;
    bool prev_lethe_binary_found_ = false;
    guint sleep_timer_id_ = 0;

    void init_webkit();
    void build_ui();
    void build_toolbar();
    void build_bookmarks_bar();
    void build_side_panel();
    void rebuild_bookmarks_bar();
    void refresh_side_panel();

    BrowserTab* find_tab(int id);
    BrowserTab* active_tab();
    int active_tab_index() const;
    void select_tab(int id);
    void close_tab(int id);
    void reopen_closed_tab();
    void sync_ui_to_active_tab();
    void rebuild_tab_bar();
    void save_session();

    // Popovers & Menus
    void show_history_popup(GtkWidget* anchor, bool forward);
    void show_shield_popover();
    void show_lethe_popover();
    void show_downloads_popover();
    void show_app_menu();

    // Downloads & Tab Sleep
    void handle_download_started(WebKitDownload* download);
    void check_idle_tabs_for_sleep();
    void sleep_all_background_tabs();
    void clear_browsing_data();

    // Keyboard shortcuts
    gboolean handle_key_press(GdkEventKey* ev);
    void toggle_fullscreen();
};

} // namespace titan

