#include "lethe_manager.h"

#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <sys/wait.h>
#include <unistd.h>

namespace titan {

namespace fs = std::filesystem;
using json = nlohmann::json;

LetheManager::LetheManager(const BrowserConfig& config)
    : config_(config) {
    status_.base_url = base_url();
    soup_ = soup_session_new();
    soup_session_set_timeout(soup_, 2);
}

LetheManager::~LetheManager() {
    stop();
    if (soup_) {
        g_object_unref(soup_);
        soup_ = nullptr;
    }
}

std::string LetheManager::base_url() const {
    std::string url = config_.lethe_url.empty() ? "http://127.0.0.1:8080" : config_.lethe_url;
    while (!url.empty() && url.back() == '/') url.pop_back();
    return url;
}

void LetheManager::set_status_callback(StatusCallback cb) {
    on_status_ = std::move(cb);
}

void LetheManager::update_config(const BrowserConfig& config) {
    config_ = config;
    status_.base_url = base_url();
    spawn_attempted_ = false;
    status_.binary_found = !locate_lethe_binary().empty();
    probe_now();
}

static bool is_executable(const fs::path& p) {
    return !p.empty() && fs::exists(p) && !fs::is_directory(p) && access(p.c_str(), X_OK) == 0;
}

std::string LetheManager::locate_lethe_binary() const {
    if (!config_.lethe_binary.empty() && is_executable(config_.lethe_binary)) {
        return config_.lethe_binary;
    }

    // Check beside current executable and in standard system locations
    std::vector<fs::path> candidates;
    try {
        auto self = fs::read_symlink("/proc/self/exe").parent_path();
        candidates.push_back(self / "lethe");
        candidates.push_back(self / ".." / "target" / "release" / "lethe");
        candidates.push_back(self / ".." / ".." / "target" / "release" / "lethe");
    } catch (...) {}

    candidates.push_back("/usr/local/bin/lethe");
    candidates.push_back("/usr/bin/lethe");
    if (const char* home = std::getenv("HOME"); home && *home) {
        candidates.push_back(fs::path(home) / ".local" / "bin" / "lethe");
        candidates.push_back(fs::path(home) / ".cargo" / "bin" / "lethe");
    }

    for (const auto& c : candidates) {
        if (is_executable(c)) return c.string();
    }

    if (gchar* found = g_find_program_in_path("lethe")) {
        std::string res(found);
        g_free(found);
        return res;
    }
    return {};
}

std::string LetheManager::locate_lethe_config() const {
    if (!config_.lethe_config_path.empty() && fs::exists(config_.lethe_config_path)) {
        return config_.lethe_config_path;
    }

    std::vector<fs::path> candidates;
    if (const char* home = std::getenv("HOME"); home && *home) {
        candidates.push_back(fs::path(home) / ".config" / "lethe" / "lethe.toml");
    }
    candidates.push_back("/etc/lethe/lethe.toml");
    try {
        auto self = fs::read_symlink("/proc/self/exe").parent_path();
        candidates.push_back(self / ".." / "config" / "lethe.toml");
        candidates.push_back(self / ".." / ".." / "config" / "lethe.toml");
    } catch (...) {}

    for (const auto& c : candidates) {
        if (fs::exists(c)) return c.string();
    }
    return {};
}

bool LetheManager::try_spawn_sidecar() {
    if (!config_.lethe_auto_start || spawn_attempted_) return false;

    const std::string bin = locate_lethe_binary();
    status_.binary_found = !bin.empty();
    if (bin.empty()) {
        return false;
    }
    spawn_attempted_ = true;

    const std::string cfg = locate_lethe_config();
    pid_t pid = fork();
    if (pid == 0) {
        // Child process: detach stdio to /dev/null and exec lethe
        setsid();
        if (FILE* f = std::fopen("/dev/null", "r+")) {
            int fd = fileno(f);
            dup2(fd, STDIN_FILENO);
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            std::fclose(f);
        }
        if (!cfg.empty()) {
            execl(bin.c_str(), bin.c_str(), cfg.c_str(), static_cast<char*>(nullptr));
        } else {
            execl(bin.c_str(), bin.c_str(), static_cast<char*>(nullptr));
        }
        _exit(127);
    } else if (pid > 0) {
        child_pid_ = pid;
        status_.managed_by_browser = true;
        return true;
    }
    return false;
}

void LetheManager::start() {
    status_.binary_found = !locate_lethe_binary().empty();
    probe_now();
    if (poll_timer_id_ == 0) {
        poll_timer_id_ = g_timeout_add_seconds(10, on_poll_tick, this);
    }
}

void LetheManager::stop() {
    retry_attempts_left_ = 0;
    if (retry_timer_id_ != 0) {
        g_source_remove(retry_timer_id_);
        retry_timer_id_ = 0;
    }
    if (poll_timer_id_ != 0) {
        g_source_remove(poll_timer_id_);
        poll_timer_id_ = 0;
    }
    if (child_pid_ > 0) {
        kill(child_pid_, SIGTERM);
        int wstatus = 0;
        for (int i = 0; i < 10; ++i) {
            if (waitpid(child_pid_, &wstatus, WNOHANG) == child_pid_) {
                child_pid_ = -1;
                break;
            }
            usleep(25000);
        }
        if (child_pid_ > 0) {
            kill(child_pid_, SIGKILL);
            waitpid(child_pid_, &wstatus, WNOHANG);
            child_pid_ = -1;
        }
    }
}

gboolean LetheManager::on_poll_tick(gpointer user_data) {
    auto* self = static_cast<LetheManager*>(user_data);
    self->probe_now();
    return G_SOURCE_CONTINUE;
}

void LetheManager::probe_now() {
    if (probing_ || !soup_) return;

    // Reap child if it exited prematurely
    if (child_pid_ > 0) {
        int wstatus = 0;
        if (waitpid(child_pid_, &wstatus, WNOHANG) == child_pid_) {
            child_pid_ = -1;
            status_.managed_by_browser = false;
        }
    }

    if (!status_.online) {
        status_.binary_found = !locate_lethe_binary().empty();
    }

    probing_ = true;
    const std::string health_url = base_url() + "/healthz";
    SoupMessage* msg = soup_message_new("GET", health_url.c_str());
    if (!msg) {
        probing_ = false;
        return;
    }

    soup_session_send_and_read_async(
        soup_, msg, G_PRIORITY_LOW, nullptr, on_health_response, this);
    g_object_unref(msg);
}

void LetheManager::on_health_response(GObject* source, GAsyncResult* res, gpointer user_data) {
    auto* self = static_cast<LetheManager*>(user_data);
    self->probing_ = false;

    GError* err = nullptr;
    GBytes* bytes = soup_session_send_and_read_finish(SOUP_SESSION(source), res, &err);

    bool ok = false;
    if (bytes && !err) {
        gsize len = 0;
        const char* data = static_cast<const char*>(g_bytes_get_data(bytes, &len));
        if (data && len > 0) {
            try {
                auto j = json::parse(data, data + len);
                if (j.value("status", "") == "ok") {
                    ok = true;
                    self->status_.online = true;
                    self->status_.base_url = self->base_url();
                    self->status_.egress = j.value("egress", "direct");
                    self->status_.cache_bytes = j.value("cache_bytes", 0ULL);
                    self->status_.cache_entries = j.value("cache_entries", 0ULL);
                    self->status_.breakers_open = j.value("breakers_open", 0ULL);
                    self->status_.engines.clear();
                    if (j.contains("engines") && j["engines"].is_array()) {
                        for (const auto& e : j["engines"]) {
                            if (e.is_string()) self->status_.engines.push_back(e.get<std::string>());
                        }
                    }
                    if (j.contains("adblock") && j["adblock"].is_object()) {
                        const auto& ab = j["adblock"];
                        self->status_.adblock_enabled = ab.value("enabled", false);
                        self->status_.adblock_rules = ab.value("rules", 0ULL);
                        self->status_.adblock_blocked = ab.value("blocked_total", 0ULL);
                    }
                }
            } catch (...) {}
        }
        g_bytes_unref(bytes);
    }
    if (err) g_error_free(err);

    if (ok) {
        self->retry_attempts_left_ = 0;
        if (self->retry_timer_id_ != 0) {
            g_source_remove(self->retry_timer_id_);
            self->retry_timer_id_ = 0;
        }
    } else {
        self->status_.online = false;
        self->status_.engines.clear();
        if (self->try_spawn_sidecar()) {
            // Re-probe at short stepped intervals after spawning sidecar so cold starts connect quickly.
            self->retry_attempts_left_ = 8;
            if (self->retry_timer_id_ == 0) {
                self->retry_timer_id_ = g_timeout_add(350, [](gpointer d) -> gboolean {
                    auto* m = static_cast<LetheManager*>(d);
                    if (m->status_.online || m->retry_attempts_left_ <= 0) {
                        m->retry_timer_id_ = 0;
                        m->retry_attempts_left_ = 0;
                        return G_SOURCE_REMOVE;
                    }
                    --m->retry_attempts_left_;
                    m->probe_now();
                    return G_SOURCE_CONTINUE;
                }, self);
            }
        }
    }

    self->notify();
}

void LetheManager::notify() {
    if (on_status_) {
        on_status_(status_);
    }
}

} // namespace titan

