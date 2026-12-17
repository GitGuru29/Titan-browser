#pragma once

#include <filesystem>
#include <string>

namespace titan {

struct ThemePalette {
    bool is_dark = true;
    std::string accent = "#7C3AED";
    std::string accent2 = "#06B6D4";
    std::string crust = "#0D1117";
    std::string mantle = "#141923";
    std::string base = "#1A202E";
    std::string surface0 = "#232B3B";
    std::string surface1 = "#2E384D";
    std::string border = "#313C52";
    std::string text_high = "#F1F5F9";
    std::string text_mid = "#CBD5E1";
    std::string text_low = "#8B98B0";
    std::string success = "#10B981";
    std::string warning = "#F59E0B";
    std::string danger = "#F43F5E";
};

struct BrowserConfig {
    // Search & Lethe
    std::string default_search_engine = "lethe"; // lethe | ddg | brave | wikipedia | google | custom
    std::string custom_search_url = "https://duckduckgo.com/?q=%s";
    std::string lethe_url = "http://127.0.0.1:8080";
    bool lethe_auto_start = true;
    std::string lethe_binary = ""; // auto-detected if empty
    std::string lethe_config_path = ""; // auto-detected if empty
    std::string homepage = "titan://newtab";

    // Privacy & Adblock
    bool adblock_enabled = true;
    bool strip_trackers = true;
    bool itp_enabled = true;
    bool https_first = true;
    bool send_dnt = true;
    bool restore_session = true;

    // Performance & RAM management
    int tab_sleep_minutes = 15;   // 0 = disabled
    int max_process_ram_mb = 384; // WebKitMemoryPressureSettings soft cap
    bool hardware_acceleration = true;
    bool smooth_scrolling = true;

    // UI
    std::string theme_mode = "auto"; // auto | dark | light
    bool show_bookmarks_bar = true;
    std::string download_dir = ""; // defaults to ~/Downloads
    double default_zoom = 1.0;

    static std::filesystem::path config_dir();
    static std::filesystem::path data_dir();
    static std::filesystem::path cache_dir();
    static std::filesystem::path config_file();

    bool load();
    bool save() const;

    // Build final search URL for a raw query; falls back to fallback engine if lethe_online == false
    std::string build_search_url(const std::string& query, bool lethe_online) const;
};

ThemePalette load_archtitan_theme(const std::string& theme_mode);
std::string build_browser_css(const ThemePalette& p, bool incognito);
std::string url_encode(const std::string& input);

} // namespace titan

