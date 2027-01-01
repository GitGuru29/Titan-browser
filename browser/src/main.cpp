#include "adblock.h"
#include "app_config.h"
#include "browser_window.h"
#include "database.h"
#include "lethe_manager.h"

#include <algorithm>
#include <cstdlib>
#include <gtk/gtk.h>
#include <iostream>
#include <malloc.h>
#include <memory>
#include <string>
#include <vector>
#include <webkit2/webkit2.h>

namespace titan {

struct TitanApp {
    BrowserConfig config;
    Database db;
    std::unique_ptr<LetheManager> lethe;
    std::unique_ptr<AdblockEngine> adblock;
    std::vector<std::unique_ptr<BrowserWindow>> windows;
    GtkApplication* gtk_app = nullptr;

    void spawn_window(bool incognito, const std::vector<std::string>& urls) {
        WindowAppBridge bridge;
        bridge.config = &config;
        bridge.db = &db;
        bridge.lethe = lethe.get();
        bridge.adblock = adblock.get();
        bridge.on_new_window = [this](bool inc, const std::string& initial_url) {
            std::vector<std::string> u;
            if (!initial_url.empty()) u.push_back(initial_url);
            spawn_window(inc, u);
        };

        auto win = std::make_unique<BrowserWindow>(gtk_app, incognito, std::move(bridge), urls);
        BrowserWindow* raw = win.get();
        GtkWidget* gtk_win = win->window();

        struct WindowDestroyCtx {
            TitanApp* app;
            BrowserWindow* win;
        };
        auto* ctx = new WindowDestroyCtx{this, raw};
        auto on_destroy = +[](GtkWidget*, gpointer d) {
            auto* c = static_cast<WindowDestroyCtx*>(d);
            auto& vec = c->app->windows;
            vec.erase(std::remove_if(vec.begin(), vec.end(),
                                     [w = c->win](const auto& p) { return p.get() == w; }),
                      vec.end());
            delete c;
        };
        g_signal_connect(gtk_win, "destroy", G_CALLBACK(on_destroy), ctx);

        windows.push_back(std::move(win));
    }
};

} // namespace titan

static void configure_memory_pressure(int max_ram_mb) {
    WebKitMemoryPressureSettings* mps = webkit_memory_pressure_settings_new();
    webkit_memory_pressure_settings_set_memory_limit(mps, static_cast<guint>(std::clamp(max_ram_mb, 128, 2048)));
    // Set strict threshold BEFORE conservative threshold (WebKit asserts conservative < strict)
    webkit_memory_pressure_settings_set_strict_threshold(mps, 0.65);
    webkit_memory_pressure_settings_set_conservative_threshold(mps, 0.35);
    webkit_memory_pressure_settings_set_kill_threshold(mps, 0.0);
    webkit_memory_pressure_settings_set_poll_interval(mps, 10.0);
    webkit_website_data_manager_set_memory_pressure_settings(mps);
    webkit_memory_pressure_settings_free(mps);
}

int main(int argc, char** argv) {
    setenv("MALLOC_ARENA_MAX", "2", 0);
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i] ? argv[i] : "";
        if (arg == "--version" || arg == "-v") {
            std::cout << "Titan Browser 2.0.0 (C++20 / WebKitGTK / Lethe)\n";
            return 0;
        }
        if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: titan-browser [OPTIONS] [URL...]\n"
                      << "  -i, --incognito    Open an ephemeral incognito window\n"
                      << "  -n, --new-window   Open a new browser window\n"
                      << "  -v, --version      Show version information\n"
                      << "  -h, --help         Show this help message\n";
            return 0;
        }
    }

    titan::TitanApp state;
    state.config.load();
    state.db.open((titan::BrowserConfig::data_dir() / "titan.db").string());

    // Enforce low-RAM per-WebProcess memory pressure before any WebKit context is created
    configure_memory_pressure(state.config.max_process_ram_mb);

    GtkApplication* app = gtk_application_new(
        "org.archtitan.TitanBrowser",
        static_cast<GApplicationFlags>(G_APPLICATION_HANDLES_COMMAND_LINE));
    state.gtk_app = app;

    g_signal_connect(app, "startup", G_CALLBACK(+[](GApplication*, gpointer d) {
        auto* st = static_cast<titan::TitanApp*>(d);
        st->lethe = std::make_unique<titan::LetheManager>(st->config);
        st->lethe->set_status_callback([st](const titan::LetheStatus& ls) {
            for (auto& w : st->windows) w->on_lethe_status_updated(ls);
        });
        st->lethe->start();

        st->adblock = std::make_unique<titan::AdblockEngine>();
        st->adblock->initialize(
            (titan::BrowserConfig::cache_dir() / "adblock-dfa").string(),
            [st](size_t count) {
                for (auto& w : st->windows) w->on_adblock_ready(count);
            });
        malloc_trim(0);
    }), &state);

    g_signal_connect(app, "command-line",
                     G_CALLBACK(+[](GApplication*, GApplicationCommandLine* cmdline, gpointer d) -> gint {
                         auto* st = static_cast<titan::TitanApp*>(d);
                         gint n_args = 0;
                         gchar** args = g_application_command_line_get_arguments(cmdline, &n_args);

                         bool incognito = false;
                         bool new_window = false;
                         std::vector<std::string> urls;

                         for (int i = 1; i < n_args; ++i) {
                             std::string arg = args[i] ? args[i] : "";
                             if (arg == "--incognito" || arg == "-i") {
                                 incognito = true;
                             } else if (arg == "--new-window" || arg == "-n") {
                                 new_window = true;
                             } else if (arg == "--version" || arg == "-v") {
                                 std::cout << "Titan Browser 2.0.0 (C++20 / WebKitGTK / Lethe)\n";
                                 g_strfreev(args);
                                 return 0;
                             } else if (!arg.empty() && arg[0] != '-') {
                                 urls.push_back(arg);
                             }
                         }
                         g_strfreev(args);

                         if (st->windows.empty() || incognito || new_window) {
                             st->spawn_window(incognito, urls);
                         } else {
                             auto* win = st->windows.front().get();
                             for (const auto& u : urls) win->open_tab(u, true);
                             gtk_window_present(GTK_WINDOW(win->window()));
                         }
                         return 0;
                     }),
                     &state);

    g_signal_connect(app, "shutdown", G_CALLBACK(+[](GApplication*, gpointer d) {
        auto* st = static_cast<titan::TitanApp*>(d);
        st->windows.clear();
        if (st->lethe) st->lethe->stop();
        st->db.close();
    }), &state);

    int status = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);
    return status;
}
