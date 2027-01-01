#pragma once

#include "app_config.h"
#include "database.h"
#include "lethe_manager.h"

#include <functional>
#include <gtk/gtk.h>
#include <string>

namespace titan {

struct OmniboxCallbacks {
    std::function<void(const std::string& resolved_url)> on_navigate;
    std::function<void()> on_toggle_bookmark;
    std::function<void()> on_reset_zoom;
};

class Omnibox {
public:
    Omnibox(BrowserConfig* config, Database* db, LetheManager* lethe, OmniboxCallbacks cb);
    ~Omnibox();

    GtkWidget* widget() const { return wrap_; }
    GtkWidget* entry() const { return entry_; }

    void set_url(const std::string& url);
    void set_bookmarked(bool bookmarked);
    void set_zoom_level(double zoom);
    void focus_and_select();
    void focus_for_search();

    std::string resolve_input(const std::string& raw) const;

private:
    BrowserConfig* config_ = nullptr;
    Database* db_ = nullptr;
    LetheManager* lethe_ = nullptr;
    OmniboxCallbacks cb_;

    GtkWidget* wrap_ = nullptr;
    GtkWidget* sec_btn_ = nullptr;
    GtkWidget* entry_ = nullptr;
    GtkWidget* zoom_btn_ = nullptr;
    GtkWidget* star_btn_ = nullptr;
    GtkWidget* suggest_pop_ = nullptr;
    GtkWidget* suggest_list_ = nullptr;

    std::string current_url_;
    bool updating_text_ = false;
    bool bookmarked_ = false;

    void update_security_icon(const std::string& url);
    void update_suggestions(const std::string& text);
    void hide_suggestions();
    void show_security_popover();
};

} // namespace titan

