#pragma once

#include <cstdint>
#include <sqlite3.h>
#include <string>
#include <vector>

namespace titan {

struct HistoryEntry {
    int64_t id = 0;
    std::string url;
    std::string title;
    int visit_count = 1;
    int64_t last_visit = 0; // unix epoch seconds
};

struct BookmarkEntry {
    int64_t id = 0;
    std::string url;
    std::string title;
    std::string folder = "Bookmarks Bar";
    int64_t created_at = 0;
};

struct DownloadEntry {
    int64_t id = 0;
    std::string url;
    std::string destination;
    std::string filename;
    int64_t total_bytes = 0;
    std::string state = "completed"; // active | completed | cancelled | failed
    int64_t created_at = 0;
};

struct SessionTab {
    std::string url;
    std::string title;
    bool pinned = false;
    std::string group_name;
    std::string group_color;
};

class Database {
public:
    Database() = default;
    ~Database();

    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    bool open(const std::string& path);
    void close();

    // History
    void record_visit(const std::string& url, const std::string& title);
    std::vector<HistoryEntry> search_history(const std::string& query, int limit = 50);
    std::vector<HistoryEntry> recent_history(int limit = 100);
    std::vector<HistoryEntry> top_sites(int limit = 8);
    void delete_history_entry(int64_t id);
    void clear_history();

    // Bookmarks
    bool add_bookmark(const std::string& url, const std::string& title,
                      const std::string& folder = "Bookmarks Bar");
    bool remove_bookmark_by_url(const std::string& url);
    bool remove_bookmark_by_id(int64_t id);
    bool is_bookmarked(const std::string& url);
    std::vector<BookmarkEntry> list_bookmarks(const std::string& folder = "");
    std::vector<BookmarkEntry> search_bookmarks(const std::string& query, int limit = 20);

    // Downloads
    int64_t add_download(const std::string& url, const std::string& destination,
                         const std::string& filename);
    void update_download(int64_t id, int64_t total_bytes, const std::string& state);
    std::vector<DownloadEntry> recent_downloads(int limit = 50);
    void clear_downloads();

    // Session restore
    void save_session(const std::vector<SessionTab>& tabs, int active_index);
    std::vector<SessionTab> load_session(int& active_index);

private:
    sqlite3* db_ = nullptr;
    bool exec(const char* sql);
    void seed_default_bookmarks_if_empty();
};

} // namespace titan

