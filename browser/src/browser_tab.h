#pragma once

#include "adblock.h"
#include "app_config.h"

#include <chrono>
#include <functional>
#include <gtk/gtk.h>
#include <string>
#include <webkit2/webkit2.h>

namespace titan {

struct BrowserTabCallbacks {
    std::function<void(int tab_id)> on_state_changed;
    std::function<void(int tab_id, const std::string& url, const std::string& title)> on_page_committed;
    std::function<void(const std::string& url, bool switch_to)> on_open_new_tab;
    std::function<void(bool fullscreen)> on_fullscreen_changed;
    std::function<bool()> is_lethe_online;
    std::function<void()> on_lethe_requested;
};

class BrowserTab {
public:
    BrowserTab(int id,
               WebKitWebContext* web_context,
               WebKitUserContentManager* content_manager,
               WebKitSettings* settings,
               const BrowserConfig* config,
               BrowserTabCallbacks cb);
    ~BrowserTab();

    BrowserTab(const BrowserTab&) = delete;
    BrowserTab& operator=(const BrowserTab&) = delete;

    int id() const { return id_; }
    GtkWidget* widget() const { return overlay_; }
    WebKitWebView* web_view() const { return web_view_; }

    void load_url(const std::string& url);
    void reload(bool bypass_cache = false);
    void stop();
    void go_back();
    void go_forward();
    bool can_go_back() const;
    bool can_go_forward() const;

    // Memory Saver: terminate WebProcess to reclaim renderer RAM; reload on wake
    void sleep_tab();
    void wake_tab();
    bool is_sleeping() const { return sleeping_; }
    void touch_activity();
    std::chrono::steady_clock::time_point last_active() const { return last_active_; }

    // Audio, Zoom, Find, DevTools, Print
    void toggle_mute();
    bool is_muted() const { return muted_; }
    bool is_playing_audio() const;
    void set_zoom(double level);
    double zoom() const;

    void show_find_bar();
    void hide_find_bar();
    void find_next();
    void find_previous();

    void toggle_inspector();
    void print_page();

    // Metadata
    std::string url() const;
    std::string title() const;
    bool is_loading() const { return loading_; }
    GdkPixbuf* favicon() const { return favicon_; }

    bool pinned = false;
    std::string group_id;

private:
    int id_ = 0;
    const BrowserConfig* config_ = nullptr;
    BrowserTabCallbacks cb_;

    GtkWidget* overlay_ = nullptr;
    WebKitWebView* web_view_ = nullptr;
    GtkWidget* progress_bar_ = nullptr;
    GtkWidget* status_label_ = nullptr;

    // Floating Chrome-style Find Bar
    GtkWidget* find_box_ = nullptr;
    GtkWidget* find_entry_ = nullptr;
    GtkWidget* find_count_lbl_ = nullptr;
    GtkWidget* find_case_btn_ = nullptr;
    bool find_case_sensitive_ = false;

    std::string cached_url_ = "titan://newtab";
    std::string cached_title_ = "New Tab";
    bool loading_ = false;
    bool sleeping_ = false;
    bool muted_ = false;
    bool inspector_open_ = false;
    GdkPixbuf* favicon_ = nullptr;
    std::chrono::steady_clock::time_point last_active_;

    void build_find_bar();
    void trigger_find();
    void update_favicon();
    void emit_change();
};

} // namespace titan

