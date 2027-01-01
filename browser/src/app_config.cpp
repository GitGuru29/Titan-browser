#include "app_config.h"

#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <nlohmann/json.hpp>
#include <sstream>

namespace titan {

namespace fs = std::filesystem;
using json = nlohmann::json;

static fs::path home_dir() {
    if (const char* h = std::getenv("HOME"); h && *h) {
        return fs::path(h);
    }
    return fs::path("/tmp");
}

fs::path BrowserConfig::config_dir() {
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) {
        return fs::path(xdg) / "titan-browser";
    }
    return home_dir() / ".config" / "titan-browser";
}

fs::path BrowserConfig::data_dir() {
    if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && *xdg) {
        return fs::path(xdg) / "titan-browser";
    }
    return home_dir() / ".local" / "share" / "titan-browser";
}

fs::path BrowserConfig::cache_dir() {
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg) {
        return fs::path(xdg) / "titan-browser";
    }
    return home_dir() / ".cache" / "titan-browser";
}

fs::path BrowserConfig::config_file() {
    return config_dir() / "settings.json";
}

bool BrowserConfig::load() {
    if (download_dir.empty()) {
        download_dir = (home_dir() / "Downloads").string();
    }

    const auto path = config_file();
    if (!fs::exists(path)) {
        return false;
    }

    try {
        std::ifstream f(path);
        json j = json::parse(f);

        auto get_str = [&](const char* k, std::string& dst) {
            if (j.contains(k) && j[k].is_string()) dst = j[k].get<std::string>();
        };
        auto get_bool = [&](const char* k, bool& dst) {
            if (j.contains(k) && j[k].is_boolean()) dst = j[k].get<bool>();
        };
        auto get_int = [&](const char* k, int& dst) {
            if (j.contains(k) && j[k].is_number_integer()) dst = j[k].get<int>();
        };

        get_str("default_search_engine", default_search_engine);
        get_str("custom_search_url", custom_search_url);
        get_str("lethe_url", lethe_url);
        get_bool("lethe_auto_start", lethe_auto_start);
        get_str("lethe_binary", lethe_binary);
        get_str("lethe_config_path", lethe_config_path);
        get_str("homepage", homepage);

        get_bool("adblock_enabled", adblock_enabled);
        get_bool("strip_trackers", strip_trackers);
        get_bool("itp_enabled", itp_enabled);
        get_bool("https_first", https_first);
        get_bool("send_dnt", send_dnt);
        get_bool("restore_session", restore_session);

        get_int("tab_sleep_minutes", tab_sleep_minutes);
        get_int("max_process_ram_mb", max_process_ram_mb);
        get_bool("hardware_acceleration", hardware_acceleration);
        get_bool("smooth_scrolling", smooth_scrolling);

        get_str("theme_mode", theme_mode);
        get_bool("show_bookmarks_bar", show_bookmarks_bar);
        get_str("download_dir", download_dir);
        if (j.contains("default_zoom") && j["default_zoom"].is_number()) {
            default_zoom = j["default_zoom"].get<double>();
        }
        return true;
    } catch (...) {
        return false;
    }
}

bool BrowserConfig::save() const {
    try {
        fs::create_directories(config_dir());
        json j{
            {"default_search_engine", default_search_engine},
            {"custom_search_url", custom_search_url},
            {"lethe_url", lethe_url},
            {"lethe_auto_start", lethe_auto_start},
            {"lethe_binary", lethe_binary},
            {"lethe_config_path", lethe_config_path},
            {"homepage", homepage},
            {"adblock_enabled", adblock_enabled},
            {"strip_trackers", strip_trackers},
            {"itp_enabled", itp_enabled},
            {"https_first", https_first},
            {"send_dnt", send_dnt},
            {"restore_session", restore_session},
            {"tab_sleep_minutes", tab_sleep_minutes},
            {"max_process_ram_mb", max_process_ram_mb},
            {"hardware_acceleration", hardware_acceleration},
            {"smooth_scrolling", smooth_scrolling},
            {"theme_mode", theme_mode},
            {"show_bookmarks_bar", show_bookmarks_bar},
            {"download_dir", download_dir},
            {"default_zoom", default_zoom},
        };
        std::ofstream f(config_file());
        f << j.dump(2) << '\n';
        return f.good();
    } catch (...) {
        return false;
    }
}

std::string url_encode(const std::string& input) {
    std::ostringstream out;
    out << std::uppercase << std::hex;
    for (unsigned char c : input) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out << static_cast<char>(c);
        } else if (c == ' ') {
            out << '+';
        } else {
            out << '%' << std::setw(2) << std::setfill('0') << static_cast<int>(c);
        }
    }
    return out.str();
}

std::string BrowserConfig::build_search_url(const std::string& query, bool lethe_online) const {
    const std::string enc = url_encode(query);
    std::string engine = default_search_engine;
    if (engine == "lethe" && !lethe_online) {
        engine = "ddg"; // graceful fallback when Lethe sidecar isn't available yet
    }

    if (engine == "lethe") {
        std::string base = lethe_url;
        while (!base.empty() && base.back() == '/') base.pop_back();
        return base + "/search?q=" + enc;
    }
    if (engine == "brave") {
        return "https://search.brave.com/search?q=" + enc;
    }
    if (engine == "wikipedia") {
        return "https://en.wikipedia.org/w/index.php?search=" + enc;
    }
    if (engine == "google") {
        return "https://www.google.com/search?q=" + enc;
    }
    if (engine == "custom" && !custom_search_url.empty()) {
        std::string out = custom_search_url;
        auto pos = out.find("%s");
        if (pos != std::string::npos) {
            out.replace(pos, 2, enc);
            return out;
        }
        return out + enc;
    }
    return "https://duckduckgo.com/?q=" + enc;
}

static ThemePalette default_dark_palette() {
    return ThemePalette{};
}

static ThemePalette default_light_palette() {
    ThemePalette p;
    p.is_dark = false;
    p.accent = "#7C3AED";
    p.accent2 = "#0284C7";
    p.crust = "#E5ECF6";
    p.mantle = "#F1F5FB";
    p.base = "#FFFFFF";
    p.surface0 = "#E2E8F0";
    p.surface1 = "#CBD5E1";
    p.border = "#CBD5E1";
    p.text_high = "#0F172A";
    p.text_mid = "#334155";
    p.text_low = "#64748B";
    p.success = "#059669";
    p.warning = "#D97706";
    p.danger = "#E11D48";
    return p;
}

ThemePalette load_archtitan_theme(const std::string& theme_mode) {
    if (theme_mode == "dark") return default_dark_palette();
    if (theme_mode == "light") return default_light_palette();

    // Auto: read live ArchTitan Spatial Glass theme JSON if present
    const fs::path candidates[] = {
        home_dir() / ".config" / "archtitan" / "theme.json",
        fs::path("/usr/share/archtitan/themes/archtitan-dark.json"),
        fs::path("/usr/share/archtitan/themes/archtitan-light.json"),
    };

    for (const auto& path : candidates) {
        if (!fs::exists(path)) continue;
        try {
            std::ifstream f(path);
            json j = json::parse(f);
            bool is_dark = j.value("isDark", true);
            ThemePalette p = is_dark ? default_dark_palette() : default_light_palette();
            p.is_dark = is_dark;
            if (j.contains("accent") && j["accent"].is_string()) p.accent = j["accent"];
            if (j.contains("accent2") && j["accent2"].is_string()) p.accent2 = j["accent2"];
            if (j.contains("palette") && j["palette"].is_object()) {
                const auto& pal = j["palette"];
                auto pull = [&](const char* k, std::string& dst) {
                    if (pal.contains(k) && pal[k].is_string()) dst = pal[k];
                };
                pull("crust", p.crust);
                pull("mantle", p.mantle);
                pull("base", p.base);
                pull("surface0", p.surface0);
                pull("surface1", p.surface1);
                pull("border", p.border);
                pull("textHigh", p.text_high);
                pull("textMid", p.text_mid);
                pull("textLow", p.text_low);
                pull("success", p.success);
                pull("warning", p.warning);
                pull("danger", p.danger);
            }
            return p;
        } catch (...) {
            continue;
        }
    }
    return default_dark_palette();
}

std::string build_browser_css(const ThemePalette& pal, bool incognito) {
    ThemePalette p = pal;
    if (incognito) {
        p.is_dark = true;
        p.crust = "#120E1D";
        p.mantle = "#1B152B";
        p.base = "#221A36";
        p.surface0 = "#2D2246";
        p.surface1 = "#3A2C59";
        p.border = "#48376B";
        p.accent = "#A78BFA";
        p.text_high = "#F5F3FF";
        p.text_mid = "#DDD6FE";
        p.text_low = "#A78BFA";
    }

    std::ostringstream css;
    css << R"CSS(
window.titan-window {
    background-color: )CSS" << p.crust << R"CSS(;
    color: )CSS" << p.text_high << R"CSS(;
    font-family: "Inter", "Cantarell", "Noto Sans", sans-serif;
    font-size: 13px;
}

.titan-tabstrip {
    background-color: )CSS" << p.crust << R"CSS(;
    padding: 6px 8px 0px 8px;
    min-height: 36px;
}

.titan-tab {
    background-color: transparent;
    color: )CSS" << p.text_mid << R"CSS(;
    border: none;
    border-radius: 10px 10px 0px 0px;
    padding: 5px 8px 6px 10px;
    margin: 0px 1px;
    min-height: 30px;
    transition: background-color 120ms ease;
}

.titan-tab:hover {
    background-color: )CSS" << p.surface0 << R"CSS(;
    color: )CSS" << p.text_high << R"CSS(;
}

.titan-tab.active {
    background-color: )CSS" << p.mantle << R"CSS(;
    color: )CSS" << p.text_high << R"CSS(;
    font-weight: 600;
}

.titan-tab.sleeping {
    opacity: 0.65;
}

.titan-tab-title {
    font-size: 12px;
}

.titan-tab-close, .titan-tab-audio {
    background: transparent;
    border: none;
    box-shadow: none;
    border-radius: 999px;
    min-width: 18px;
    min-height: 18px;
    padding: 0px;
    color: )CSS" << p.text_low << R"CSS(;
}

.titan-tab-close:hover, .titan-tab-audio:hover {
    background-color: )CSS" << p.surface1 << R"CSS(;
    color: )CSS" << p.text_high << R"CSS(;
}

.titan-group-pill {
    border: none;
    border-radius: 8px;
    padding: 2px 9px;
    margin: 4px 4px 6px 4px;
    font-size: 11px;
    font-weight: 700;
    color: #FFFFFF;
}

.titan-newtab-btn, .titan-win-btn {
    background: transparent;
    border: none;
    box-shadow: none;
    border-radius: 999px;
    min-width: 28px;
    min-height: 28px;
    padding: 0px;
    margin-bottom: 4px;
    color: )CSS" << p.text_mid << R"CSS(;
}

.titan-newtab-btn:hover, .titan-win-btn:hover {
    background-color: )CSS" << p.surface0 << R"CSS(;
    color: )CSS" << p.text_high << R"CSS(;
}

.titan-win-close:hover {
    background-color: )CSS" << p.danger << R"CSS(;
    color: #FFFFFF;
}

.titan-toolbar {
    background-color: )CSS" << p.mantle << R"CSS(;
    border-bottom: 1px solid )CSS" << p.border << R"CSS(;
    padding: 5px 8px;
}

.titan-nav-btn {
    background: transparent;
    border: none;
    box-shadow: none;
    border-radius: 999px;
    min-width: 30px;
    min-height: 30px;
    padding: 0px 4px;
    color: )CSS" << p.text_mid << R"CSS(;
}

.titan-nav-btn:hover {
    background-color: )CSS" << p.surface0 << R"CSS(;
    color: )CSS" << p.text_high << R"CSS(;
}

.titan-nav-btn:disabled {
    opacity: 0.35;
}

.titan-omnibox-wrap {
    background-color: )CSS" << p.base << R"CSS(;
    border: 1px solid )CSS" << p.border << R"CSS(;
    border-radius: 18px;
    padding: 1px 8px;
    min-height: 32px;
}

.titan-omnibox-wrap:focus-within {
    border-color: )CSS" << p.accent << R"CSS(;
    box-shadow: 0 0 0 1px )CSS" << p.accent << R"CSS(;
}

entry.titan-omnibox {
    background: transparent;
    border: none;
    box-shadow: none;
    color: )CSS" << p.text_high << R"CSS(;
    font-size: 13px;
    padding: 2px 6px;
    min-height: 26px;
}

.titan-pill-badge {
    background-color: )CSS" << p.surface0 << R"CSS(;
    color: )CSS" << p.text_mid << R"CSS(;
    border: none;
    border-radius: 12px;
    padding: 2px 8px;
    font-size: 11px;
    font-weight: 600;
    min-height: 22px;
}

.titan-pill-badge:hover {
    background-color: )CSS" << p.surface1 << R"CSS(;
    color: )CSS" << p.text_high << R"CSS(;
}

.titan-pill-online {
    color: )CSS" << p.success << R"CSS(;
}

.titan-pill-fallback {
    color: )CSS" << p.warning << R"CSS(;
}

.titan-incognito-badge {
    background-color: )CSS" << p.accent << R"CSS(;
    color: #FFFFFF;
    border-radius: 12px;
    padding: 2px 10px;
    font-size: 11px;
    font-weight: 700;
}

.titan-bookmarks-bar {
    background-color: )CSS" << p.mantle << R"CSS(;
    border-bottom: 1px solid )CSS" << p.border << R"CSS(;
    padding: 2px 8px;
    min-height: 28px;
}

.titan-bookmark-btn {
    background: transparent;
    border: none;
    box-shadow: none;
    border-radius: 12px;
    padding: 2px 9px;
    font-size: 12px;
    color: )CSS" << p.text_mid << R"CSS(;
}

.titan-bookmark-btn:hover {
    background-color: )CSS" << p.surface0 << R"CSS(;
    color: )CSS" << p.text_high << R"CSS(;
}

.titan-progress {
    min-height: 2px;
    padding: 0;
}

.titan-progress trough {
    min-height: 2px;
    background-color: transparent;
    border: none;
}

.titan-progress progress {
    min-height: 2px;
    background-color: )CSS" << p.accent << R"CSS(;
    border-radius: 0;
}

.titan-findbar {
    background-color: )CSS" << p.mantle << R"CSS(;
    border: 1px solid )CSS" << p.border << R"CSS(;
    border-radius: 12px;
    padding: 6px 10px;
    margin: 8px 16px;
    box-shadow: 0 6px 20px rgba(0, 0, 0, 0.35);
}

.titan-sidepanel {
    background-color: )CSS" << p.mantle << R"CSS(;
    border-left: 1px solid )CSS" << p.border << R"CSS(;
    padding: 8px;
}

.titan-statusbar {
    background-color: )CSS" << p.mantle << R"CSS(;
    color: )CSS" << p.text_mid << R"CSS(;
    border-top: 1px solid )CSS" << p.border << R"CSS(;
    border-right: 1px solid )CSS" << p.border << R"CSS(;
    border-radius: 0px 8px 0px 0px;
    padding: 3px 10px;
    font-size: 11px;
}

popover.titan-popover {
    background-color: )CSS" << p.mantle << R"CSS(;
    color: )CSS" << p.text_high << R"CSS(;
    border: 1px solid )CSS" << p.border << R"CSS(;
    border-radius: 12px;
    padding: 6px;
}

.titan-menu-item {
    background: transparent;
    border: none;
    box-shadow: none;
    border-radius: 8px;
    padding: 6px 10px;
    color: )CSS" << p.text_high << R"CSS(;
}

.titan-menu-item:hover {
    background-color: )CSS" << p.surface0 << R"CSS(;
}

.titan-suggestion-row {
    padding: 6px 10px;
    border-radius: 8px;
}

.titan-suggestion-row:selected, .titan-suggestion-row:hover {
    background-color: )CSS" << p.surface0 << R"CSS(;
}
)CSS";
    return css.str();
}

} // namespace titan

