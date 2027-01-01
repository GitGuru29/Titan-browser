#pragma once

#include <functional>
#include <gtk/gtk.h>
#include <string>
#include <unordered_map>
#include <vector>

namespace titan {

struct TabGroup {
    std::string id;
    std::string name;
    std::string color = "#7C3AED";
    bool collapsed = false;
};

struct TabVisualInfo {
    int id = 0;
    std::string title = "New Tab";
    std::string url;
    bool loading = false;
    bool pinned = false;
    bool playing_audio = false;
    bool muted = false;
    bool sleeping = false;
    std::string group_id;
    GdkPixbuf* favicon = nullptr;
};

struct TabBarCallbacks {
    std::function<void(int tab_id)> on_select;
    std::function<void(int tab_id)> on_close;
    std::function<void()> on_new_tab;
    std::function<void(int tab_id)> on_duplicate;
    std::function<void(int tab_id)> on_toggle_pin;
    std::function<void(int tab_id)> on_toggle_mute;
    std::function<void(int tab_id)> on_sleep_tab;
    std::function<void(int tab_id, const std::string& group_name, const std::string& color)> on_new_group;
    std::function<void(int tab_id, const std::string& group_id)> on_assign_group;
    std::function<void(int tab_id)> on_remove_from_group;
    std::function<void(int tab_id)> on_close_others;
    std::function<void(int tab_id)> on_close_to_right;
    std::function<void()> on_minimize;
    std::function<void()> on_maximize;
    std::function<void()> on_quit_window;
};

class TabBar {
public:
    explicit TabBar(bool incognito, TabBarCallbacks callbacks);
    ~TabBar();

    GtkWidget* widget() const { return root_; }

    void rebuild(const std::vector<TabVisualInfo>& tabs,
                 const std::vector<TabGroup>& groups,
                 int active_tab_id);

    void show_tab_search_popover(const std::vector<TabVisualInfo>& tabs);

private:
    bool incognito_ = false;
    TabBarCallbacks cb_;
    GtkWidget* root_ = nullptr;
    GtkWidget* tabs_box_ = nullptr;
    GtkWidget* new_tab_btn_ = nullptr;
    GtkWidget* tab_search_btn_ = nullptr;

    std::vector<TabGroup> last_groups_;
    std::vector<TabVisualInfo> last_tabs_;
    int active_tab_id_ = -1;

    GtkWidget* create_tab_widget(const TabVisualInfo& info, const std::string& group_color);
    void show_tab_context_menu(const TabVisualInfo& info, GdkEventButton* ev);
    void prompt_new_group(int tab_id);
};

} // namespace titan

