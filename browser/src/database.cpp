#include "database.h"

#include <ctime>
#include <filesystem>

namespace titan {

namespace fs = std::filesystem;

Database::~Database() {
    close();
}

void Database::close() {
    if (db_) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

bool Database::exec(const char* sql) {
    if (!db_) return false;
    char* err = nullptr;
    int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &err);
    if (err) sqlite3_free(err);
    return rc == SQLITE_OK;
}

bool Database::open(const std::string& path) {
    close();
    try {
        fs::create_directories(fs::path(path).parent_path());
    } catch (...) {}

    if (sqlite3_open(path.c_str(), &db_) != SQLITE_OK) {
        close();
        return false;
    }

    exec("PRAGMA journal_mode=WAL;");
    exec("PRAGMA synchronous=NORMAL;");
    exec("PRAGMA temp_store=MEMORY;");
    exec("PRAGMA cache_size=-4000;"); // 4 MB SQLite page cache cap

    const char* schema = R"SQL(
        CREATE TABLE IF NOT EXISTS history (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            url TEXT UNIQUE NOT NULL,
            title TEXT NOT NULL DEFAULT '',
            visit_count INTEGER NOT NULL DEFAULT 1,
            last_visit INTEGER NOT NULL
        );
        CREATE INDEX IF NOT EXISTS idx_history_visit ON history(last_visit DESC);

        CREATE TABLE IF NOT EXISTS bookmarks (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            url TEXT UNIQUE NOT NULL,
            title TEXT NOT NULL,
            folder TEXT NOT NULL DEFAULT 'Bookmarks Bar',
            created_at INTEGER NOT NULL
        );

        CREATE TABLE IF NOT EXISTS downloads (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            url TEXT NOT NULL,
            destination TEXT NOT NULL,
            filename TEXT NOT NULL,
            total_bytes INTEGER NOT NULL DEFAULT 0,
            state TEXT NOT NULL DEFAULT 'active',
            created_at INTEGER NOT NULL
        );

        CREATE TABLE IF NOT EXISTS session_tabs (
            idx INTEGER PRIMARY KEY,
            url TEXT NOT NULL,
            title TEXT NOT NULL DEFAULT '',
            pinned INTEGER NOT NULL DEFAULT 0,
            group_name TEXT NOT NULL DEFAULT '',
            group_color TEXT NOT NULL DEFAULT '',
            is_active INTEGER NOT NULL DEFAULT 0
        );
    )SQL";

    if (!exec(schema)) {
        close();
        return false;
    }

    seed_default_bookmarks_if_empty();
    return true;
}

void Database::seed_default_bookmarks_if_empty() {
    if (!db_) return;
    sqlite3_stmt* st = nullptr;
    int count = 0;
    if (sqlite3_prepare_v2(db_, "SELECT COUNT(*) FROM bookmarks;", -1, &st, nullptr) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) {
            count = sqlite3_column_int(st, 0);
        }
        sqlite3_finalize(st);
    }
    if (count > 0) return;

    add_bookmark("http://127.0.0.1:8080/", "Lethe Search", "Bookmarks Bar");
    add_bookmark("https://github.com/GitGuru29/ArchTitan-OS", "ArchTitan OS", "Bookmarks Bar");
    add_bookmark("https://wiki.archlinux.org/", "Arch Wiki", "Bookmarks Bar");
    add_bookmark("https://en.wikipedia.org/", "Wikipedia", "Bookmarks Bar");
    add_bookmark("https://duckduckgo.com/", "DuckDuckGo", "Bookmarks Bar");
}

static std::string col_text(sqlite3_stmt* st, int col) {
    const unsigned char* s = sqlite3_column_text(st, col);
    return s ? reinterpret_cast<const char*>(s) : std::string();
}

void Database::record_visit(const std::string& url, const std::string& title) {
    if (!db_ || url.empty() || url.rfind("titan://", 0) == 0 || url.rfind("about:", 0) == 0) {
        return;
    }
    const char* sql = R"SQL(
        INSERT INTO history(url, title, visit_count, last_visit)
        VALUES(?1, ?2, 1, ?3)
        ON CONFLICT(url) DO UPDATE SET
            title = CASE WHEN length(excluded.title) > 0 THEN excluded.title ELSE history.title END,
            visit_count = history.visit_count + 1,
            last_visit = excluded.last_visit;
    )SQL";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, url.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, title.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 3, static_cast<int64_t>(std::time(nullptr)));
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
}

std::vector<HistoryEntry> Database::search_history(const std::string& query, int limit) {
    std::vector<HistoryEntry> res;
    if (!db_) return res;
    const std::string pat = "%" + query + "%";
    const char* sql = R"SQL(
        SELECT id, url, title, visit_count, last_visit
        FROM history
        WHERE url LIKE ?1 OR title LIKE ?1
        ORDER BY visit_count DESC, last_visit DESC
        LIMIT ?2;
    )SQL";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, pat.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 2, limit);
        while (sqlite3_step(st) == SQLITE_ROW) {
            res.push_back(HistoryEntry{
                sqlite3_column_int64(st, 0),
                col_text(st, 1),
                col_text(st, 2),
                sqlite3_column_int(st, 3),
                sqlite3_column_int64(st, 4),
            });
        }
        sqlite3_finalize(st);
    }
    return res;
}

std::vector<HistoryEntry> Database::recent_history(int limit) {
    std::vector<HistoryEntry> res;
    if (!db_) return res;
    const char* sql = R"SQL(
        SELECT id, url, title, visit_count, last_visit
        FROM history
        ORDER BY last_visit DESC
        LIMIT ?1;
    )SQL";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int(st, 1, limit);
        while (sqlite3_step(st) == SQLITE_ROW) {
            res.push_back(HistoryEntry{
                sqlite3_column_int64(st, 0),
                col_text(st, 1),
                col_text(st, 2),
                sqlite3_column_int(st, 3),
                sqlite3_column_int64(st, 4),
            });
        }
        sqlite3_finalize(st);
    }
    return res;
}

std::vector<HistoryEntry> Database::top_sites(int limit) {
    std::vector<HistoryEntry> res;
    if (!db_) return res;
    const char* sql = R"SQL(
        SELECT id, url, title, visit_count, last_visit
        FROM history
        ORDER BY visit_count DESC, last_visit DESC
        LIMIT ?1;
    )SQL";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int(st, 1, limit);
        while (sqlite3_step(st) == SQLITE_ROW) {
            res.push_back(HistoryEntry{
                sqlite3_column_int64(st, 0),
                col_text(st, 1),
                col_text(st, 2),
                sqlite3_column_int(st, 3),
                sqlite3_column_int64(st, 4),
            });
        }
        sqlite3_finalize(st);
    }
    return res;
}

void Database::delete_history_entry(int64_t id) {
    if (!db_) return;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, "DELETE FROM history WHERE id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, id);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
}

void Database::clear_history() {
    exec("DELETE FROM history;");
}

bool Database::add_bookmark(const std::string& url, const std::string& title,
                            const std::string& folder) {
    if (!db_ || url.empty()) return false;
    const char* sql = R"SQL(
        INSERT INTO bookmarks(url, title, folder, created_at)
        VALUES(?1, ?2, ?3, ?4)
        ON CONFLICT(url) DO UPDATE SET
            title = excluded.title,
            folder = excluded.folder;
    )SQL";
    sqlite3_stmt* st = nullptr;
    bool ok = false;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, url.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, title.empty() ? url.c_str() : title.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 3, folder.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 4, static_cast<int64_t>(std::time(nullptr)));
        ok = (sqlite3_step(st) == SQLITE_DONE);
        sqlite3_finalize(st);
    }
    return ok;
}

bool Database::remove_bookmark_by_url(const std::string& url) {
    if (!db_) return false;
    sqlite3_stmt* st = nullptr;
    bool ok = false;
    if (sqlite3_prepare_v2(db_, "DELETE FROM bookmarks WHERE url = ?1;", -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, url.c_str(), -1, SQLITE_TRANSIENT);
        ok = (sqlite3_step(st) == SQLITE_DONE);
        sqlite3_finalize(st);
    }
    return ok;
}

bool Database::remove_bookmark_by_id(int64_t id) {
    if (!db_) return false;
    sqlite3_stmt* st = nullptr;
    bool ok = false;
    if (sqlite3_prepare_v2(db_, "DELETE FROM bookmarks WHERE id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, id);
        ok = (sqlite3_step(st) == SQLITE_DONE);
        sqlite3_finalize(st);
    }
    return ok;
}

bool Database::is_bookmarked(const std::string& url) {
    if (!db_ || url.empty()) return false;
    sqlite3_stmt* st = nullptr;
    bool found = false;
    if (sqlite3_prepare_v2(db_, "SELECT 1 FROM bookmarks WHERE url = ?1 LIMIT 1;", -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, url.c_str(), -1, SQLITE_TRANSIENT);
        found = (sqlite3_step(st) == SQLITE_ROW);
        sqlite3_finalize(st);
    }
    return found;
}

std::vector<BookmarkEntry> Database::list_bookmarks(const std::string& folder) {
    std::vector<BookmarkEntry> res;
    if (!db_) return res;
    const char* sql = folder.empty()
        ? "SELECT id, url, title, folder, created_at FROM bookmarks ORDER BY id ASC;"
        : "SELECT id, url, title, folder, created_at FROM bookmarks WHERE folder = ?1 ORDER BY id ASC;";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) == SQLITE_OK) {
        if (!folder.empty()) {
            sqlite3_bind_text(st, 1, folder.c_str(), -1, SQLITE_TRANSIENT);
        }
        while (sqlite3_step(st) == SQLITE_ROW) {
            res.push_back(BookmarkEntry{
                sqlite3_column_int64(st, 0),
                col_text(st, 1),
                col_text(st, 2),
                col_text(st, 3),
                sqlite3_column_int64(st, 4),
            });
        }
        sqlite3_finalize(st);
    }
    return res;
}

std::vector<BookmarkEntry> Database::search_bookmarks(const std::string& query, int limit) {
    std::vector<BookmarkEntry> res;
    if (!db_) return res;
    const std::string pat = "%" + query + "%";
    const char* sql = R"SQL(
        SELECT id, url, title, folder, created_at
        FROM bookmarks
        WHERE url LIKE ?1 OR title LIKE ?1
        ORDER BY id DESC
        LIMIT ?2;
    )SQL";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, pat.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 2, limit);
        while (sqlite3_step(st) == SQLITE_ROW) {
            res.push_back(BookmarkEntry{
                sqlite3_column_int64(st, 0),
                col_text(st, 1),
                col_text(st, 2),
                col_text(st, 3),
                sqlite3_column_int64(st, 4),
            });
        }
        sqlite3_finalize(st);
    }
    return res;
}

int64_t Database::add_download(const std::string& url, const std::string& destination,
                               const std::string& filename) {
    if (!db_) return -1;
    const char* sql = R"SQL(
        INSERT INTO downloads(url, destination, filename, total_bytes, state, created_at)
        VALUES(?1, ?2, ?3, 0, 'active', ?4);
    )SQL";
    sqlite3_stmt* st = nullptr;
    int64_t id = -1;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, url.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, destination.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 3, filename.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 4, static_cast<int64_t>(std::time(nullptr)));
        if (sqlite3_step(st) == SQLITE_DONE) {
            id = sqlite3_last_insert_rowid(db_);
        }
        sqlite3_finalize(st);
    }
    return id;
}

void Database::update_download(int64_t id, int64_t total_bytes, const std::string& state) {
    if (!db_ || id < 0) return;
    const char* sql = "UPDATE downloads SET total_bytes = ?1, state = ?2 WHERE id = ?3;";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, total_bytes);
        sqlite3_bind_text(st, 2, state.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 3, id);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
}

std::vector<DownloadEntry> Database::recent_downloads(int limit) {
    std::vector<DownloadEntry> res;
    if (!db_) return res;
    const char* sql = R"SQL(
        SELECT id, url, destination, filename, total_bytes, state, created_at
        FROM downloads
        ORDER BY created_at DESC
        LIMIT ?1;
    )SQL";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int(st, 1, limit);
        while (sqlite3_step(st) == SQLITE_ROW) {
            res.push_back(DownloadEntry{
                sqlite3_column_int64(st, 0),
                col_text(st, 1),
                col_text(st, 2),
                col_text(st, 3),
                sqlite3_column_int64(st, 4),
                col_text(st, 5),
                sqlite3_column_int64(st, 6),
            });
        }
        sqlite3_finalize(st);
    }
    return res;
}

void Database::clear_downloads() {
    exec("DELETE FROM downloads;");
}

void Database::save_session(const std::vector<SessionTab>& tabs, int active_index) {
    if (!db_) return;
    exec("BEGIN TRANSACTION;");
    exec("DELETE FROM session_tabs;");
    const char* sql = R"SQL(
        INSERT INTO session_tabs(idx, url, title, pinned, group_name, group_color, is_active)
        VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7);
    )SQL";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) == SQLITE_OK) {
        for (size_t i = 0; i < tabs.size(); ++i) {
            sqlite3_reset(st);
            sqlite3_bind_int(st, 1, static_cast<int>(i));
            sqlite3_bind_text(st, 2, tabs[i].url.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 3, tabs[i].title.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(st, 4, tabs[i].pinned ? 1 : 0);
            sqlite3_bind_text(st, 5, tabs[i].group_name.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 6, tabs[i].group_color.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(st, 7, static_cast<int>(i) == active_index ? 1 : 0);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
    }
    exec("COMMIT;");
}

std::vector<SessionTab> Database::load_session(int& active_index) {
    std::vector<SessionTab> res;
    active_index = 0;
    if (!db_) return res;
    const char* sql = R"SQL(
        SELECT url, title, pinned, group_name, group_color, is_active
        FROM session_tabs
        ORDER BY idx ASC;
    )SQL";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) == SQLITE_OK) {
        int idx = 0;
        while (sqlite3_step(st) == SQLITE_ROW) {
            SessionTab t;
            t.url = col_text(st, 0);
            t.title = col_text(st, 1);
            t.pinned = sqlite3_column_int(st, 2) != 0;
            t.group_name = col_text(st, 3);
            t.group_color = col_text(st, 4);
            if (sqlite3_column_int(st, 5) != 0) active_index = idx;
            res.push_back(std::move(t));
            ++idx;
        }
        sqlite3_finalize(st);
    }
    return res;
}

} // namespace titan

