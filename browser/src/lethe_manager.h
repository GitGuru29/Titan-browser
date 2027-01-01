#pragma once

#include "app_config.h"

#include <cstdint>
#include <functional>
#include <libsoup/soup.h>
#include <string>
#include <sys/types.h>
#include <vector>

namespace titan {

struct LetheStatus {
    bool online = false;
    bool managed_by_browser = false;
    bool binary_found = false;
    std::string base_url = "http://127.0.0.1:8080";
    std::string egress = "unknown";
    std::vector<std::string> engines;
    uint64_t cache_bytes = 0;
    uint64_t cache_entries = 0;
    uint64_t breakers_open = 0;
    bool adblock_enabled = false;
    uint64_t adblock_rules = 0;
    uint64_t adblock_blocked = 0;
};

class LetheManager {
public:
    using StatusCallback = std::function<void(const LetheStatus&)>;

    explicit LetheManager(const BrowserConfig& config);
    ~LetheManager();

    LetheManager(const LetheManager&) = delete;
    LetheManager& operator=(const LetheManager&) = delete;

    void start();
    void stop();
    void probe_now();
    void update_config(const BrowserConfig& config);
    void set_status_callback(StatusCallback cb);

    const LetheStatus& status() const { return status_; }
    bool is_online() const { return status_.online; }
    std::string base_url() const;

private:
    BrowserConfig config_;
    LetheStatus status_;
    StatusCallback on_status_;
    SoupSession* soup_ = nullptr;
    guint poll_timer_id_ = 0;
    guint retry_timer_id_ = 0;
    int retry_attempts_left_ = 0;
    pid_t child_pid_ = -1;
    bool spawn_attempted_ = false;
    bool probing_ = false;

    std::string locate_lethe_binary() const;
    std::string locate_lethe_config() const;
    bool try_spawn_sidecar();
    void notify();

    static gboolean on_poll_tick(gpointer user_data);
    static void on_health_response(GObject* source, GAsyncResult* res, gpointer user_data);
};

} // namespace titan

