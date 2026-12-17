#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <webkit2/webkit2.h>

namespace titan {

class AdblockEngine {
public:
    using ReadyCallback = std::function<void(size_t rule_count)>;

    AdblockEngine();
    ~AdblockEngine();

    AdblockEngine(const AdblockEngine&) = delete;
    AdblockEngine& operator=(const AdblockEngine&) = delete;

    // Compiles built-in Lethe rules + optional custom ~/.config/titan-browser/adblock.txt
    // into WebKit's native C++ DFA content filter store asynchronously.
    void initialize(const std::string& filter_store_dir, ReadyCallback on_ready = nullptr);

    // Attach or detach the compiled native filter on a WebKitUserContentManager
    void apply_to(WebKitUserContentManager* manager, bool enabled) const;

    size_t rule_count() const { return rule_count_; }
    bool is_ready() const { return filter_ != nullptr; }

    // Strip known tracking query parameters (utm_*, fbclid, gclid, etc.) matching lethe-privacy
    static std::string strip_tracking_params(const std::string& url, bool* stripped_any = nullptr);

private:
    WebKitUserContentFilterStore* store_ = nullptr;
    WebKitUserContentFilter* filter_ = nullptr;
    size_t rule_count_ = 0;
    ReadyCallback on_ready_;

    std::string store_dir_;
    std::string build_webkit_filter_json(size_t& out_count) const;
    void compile_and_save();
    static void on_filter_loaded(GObject* source, GAsyncResult* res, gpointer user_data);
    static void on_filter_saved(GObject* source, GAsyncResult* res, gpointer user_data);
};

} // namespace titan

