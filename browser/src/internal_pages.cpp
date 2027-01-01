#include "internal_pages.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <unistd.h>
#include <unordered_map>

namespace titan {

static std::string html_escape(const std::string &in) {
  std::string out;
  out.reserve(in.size() + 16);
  for (char c : in) {
    switch (c) {
    case '&':
      out += "&amp;";
      break;
    case '<':
      out += "&lt;";
      break;
    case '>':
      out += "&gt;";
      break;
    case '"':
      out += "&quot;";
      break;
    case '\'':
      out += "&#39;";
      break;
    default:
      out.push_back(c);
      break;
    }
  }
  return out;
}

static std::string url_decode(const std::string &in) {
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] == '+') {
      out.push_back(' ');
    } else if (in[i] == '%' && i + 2 < in.size()) {
      char hex[3] = {in[i + 1], in[i + 2], '\0'};
      char *end = nullptr;
      long val = std::strtol(hex, &end, 16);
      if (end == hex + 2) {
        out.push_back(static_cast<char>(val));
        i += 2;
      } else {
        out.push_back(in[i]);
      }
    } else {
      out.push_back(in[i]);
    }
  }
  return out;
}

static std::unordered_map<std::string, std::string>
parse_query(const std::string &uri) {
  std::unordered_map<std::string, std::string> params;
  auto q = uri.find('?');
  if (q == std::string::npos)
    return params;
  std::istringstream iss(uri.substr(q + 1));
  std::string pair;
  while (std::getline(iss, pair, '&')) {
    auto eq = pair.find('=');
    if (eq == std::string::npos) {
      params[url_decode(pair)] = "";
    } else {
      params[url_decode(pair.substr(0, eq))] = url_decode(pair.substr(eq + 1));
    }
  }
  return params;
}

static std::string format_time(int64_t ts) {
  if (ts <= 0)
    return "";
  std::time_t t = static_cast<std::time_t>(ts);
  std::tm tm_val{};
  localtime_r(&t, &tm_val);
  char buf[64];
  std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &tm_val);
  return std::string(buf);
}

static std::string format_bytes(int64_t bytes) {
  if (bytes <= 0)
    return "0 B";
  const char *units[] = {"B", "KB", "MB", "GB"};
  double v = static_cast<double>(bytes);
  int u = 0;
  while (v >= 1024.0 && u < 3) {
    v /= 1024.0;
    ++u;
  }
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(u == 0 ? 0 : 1) << v << " "
      << units[u];
  return oss.str();
}

static long read_self_rss_mb() {
  std::ifstream f("/proc/self/statm");
  long size_pages = 0, rss_pages = 0;
  if (f >> size_pages >> rss_pages) {
    long page_size = sysconf(_SC_PAGESIZE);
    return (rss_pages * page_size) / (1024 * 1024);
  }
  return 0;
}

static std::string page_shell(const std::string &title, const ThemePalette &p,
                              const std::string &body) {
  std::ostringstream o;
  o << "<!DOCTYPE html><html lang='en'><head><meta charset='utf-8'>"
    << "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    << "<title>" << html_escape(title) << " — Titan Browser</title>"
    << "<style>"
    << ":root{--crust:" << p.crust << ";--mantle:" << p.mantle
    << ";--base:" << p.base << ";--s0:" << p.surface0 << ";--s1:" << p.surface1
    << ";--border:" << p.border << ";--fg:" << p.text_high
    << ";--mid:" << p.text_mid << ";--low:" << p.text_low
    << ";--accent:" << p.accent << ";--accent2:" << p.accent2
    << ";--ok:" << p.success << ";--warn:" << p.warning << ";--err:" << p.danger
    << ";}"
    << "*{box-sizing:border-box;margin:0;padding:0;}"
    << "body{font-family:Inter,Cantarell,'Noto "
       "Sans',system-ui,sans-serif;background:var(--crust);color:var(--fg);min-"
       "height:100vh;padding:36px 24px;line-height:1.5;}"
    << ".wrap{max-width:920px;margin:0 auto;}"
    << ".hero{text-align:center;margin:32px auto 36px;max-width:680px;}"
    << ".brand{font-size:34px;font-weight:800;letter-spacing:-0.03em;"
       "background:linear-gradient(120deg,var(--accent),var(--accent2));-"
       "webkit-background-clip:text;-webkit-text-fill-color:transparent;margin-"
       "bottom:8px;}"
    << ".sub{color:var(--low);font-size:14px;margin-bottom:24px;}"
    << ".search-box{display:flex;gap:8px;background:var(--base);border:1px "
       "solid var(--border);border-radius:28px;padding:6px 8px 6px "
       "20px;box-shadow:0 8px 28px rgba(0,0,0,0.22);}"
    << ".search-box:focus-within{border-color:var(--accent);box-shadow:0 0 0 "
       "2px var(--accent);}"
    << ".search-box "
       "input{flex:1;background:transparent;border:none;outline:none;color:var("
       "--fg);font-size:15px;}"
    << ".btn{background:var(--accent);color:#fff;border:none;border-radius:"
       "20px;padding:9px "
       "20px;font-weight:600;font-size:13px;cursor:pointer;text-decoration:"
       "none;display:inline-flex;align-items:center;gap:6px;}"
    << ".btn:hover{filter:brightness(1.08);}"
    << ".btn-ghost{background:var(--s0);color:var(--fg);}"
    << ".btn-danger{background:var(--err);}"
    << ".pills{display:flex;flex-wrap:wrap;justify-content:center;gap:8px;"
       "margin-top:16px;}"
    << ".pill{display:inline-flex;align-items:center;gap:6px;background:var(--"
       "mantle);border:1px solid var(--border);border-radius:999px;padding:5px "
       "12px;font-size:12px;color:var(--mid);}"
    << ".dot{width:8px;height:8px;border-radius:50%;display:inline-block;}"
    << ".dot-ok{background:var(--ok);}.dot-warn{background:var(--warn);}"
    << ".grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(165px,"
       "1fr));gap:12px;margin-top:20px;}"
    << ".tile{display:flex;flex-direction:column;gap:4px;background:var(--"
       "mantle);border:1px solid var(--border);border-radius:14px;padding:14px "
       "16px;text-decoration:none;color:var(--fg);transition:transform "
       ".12s,border-color .12s;}"
    << ".tile:hover{transform:translateY(-2px);border-color:var(--accent);}"
    << ".tile-title{font-weight:600;font-size:13px;white-space:nowrap;overflow:"
       "hidden;text-overflow:ellipsis;}"
    << ".tile-url{font-size:11px;color:var(--low);white-space:nowrap;overflow:"
       "hidden;text-overflow:ellipsis;}"
    << ".card{background:var(--mantle);border:1px solid "
       "var(--border);border-radius:16px;padding:20px;margin-bottom:16px;}"
    << ".row{display:flex;align-items:center;justify-content:space-between;gap:"
       "12px;padding:10px 12px;border-radius:10px;border-bottom:1px solid "
       "var(--s0);}"
    << ".row:last-child{border-bottom:none;}"
    << ".row a{color:var(--fg);text-decoration:none;font-weight:500;}"
    << ".row a:hover{color:var(--accent2);}"
    << ".meta{font-size:12px;color:var(--low);}"
    << "h1{font-size:22px;font-weight:700;margin-bottom:16px;display:flex;"
       "align-items:center;justify-content:space-between;}"
    << "h2{font-size:15px;font-weight:700;margin-bottom:12px;color:var(--mid);"
       "text-transform:uppercase;letter-spacing:.04em;}"
    << "label{display:flex;align-items:center;justify-content:space-between;"
       "gap:16px;padding:10px 0;border-bottom:1px solid var(--s0);}"
    << "label:last-child{border-bottom:none;}"
    << "input[type=text],input[type=number],select{background:var(--base);"
       "color:var(--fg);border:1px solid "
       "var(--border);border-radius:8px;padding:7px "
       "10px;font-size:13px;min-width:220px;}"
    << ".nav-links{display:flex;justify-content:center;gap:10px;margin-top:"
       "28px;flex-wrap:wrap;}"
    << "</style></head><body><div class='wrap'>" << body
    << "</div></body></html>";
  return o.str();
}

static std::string render_newtab(InternalPageContext *ctx,
                                 const ThemePalette &pal) {
  const auto &st = ctx->lethe->status();
  std::ostringstream b;
  b << "<div class='hero'>"
    << "<div class='brand'>Titan Browser</div>"
    << "<div class='sub'>WebKitGTK C++20 Engine &middot; Powered by Lethe "
       "Metasearch</div>"
    << "<form class='search-box' method='GET' action='titan://search'>"
    << "<input type='text' name='q' autofocus placeholder='"
    << (st.online ? "Search privately with Lethe Metasearch..."
                  : "Search the web (Lethe fallback active)...")
    << "' autocomplete='off'>"
    << "<button class='btn' type='submit'>Search</button>"
    << "</form>"
    << "<div class='pills'>";

  if (st.online) {
    b << "<span class='pill'><span class='dot dot-ok'></span>Lethe Online ("
      << st.engines.size() << " engines &middot; " << html_escape(st.egress)
      << ")</span>";
  } else if (!st.binary_found) {
    b << "<span class='pill'><span class='dot dot-warn'></span>Lethe Unavailable "
         "(binary not installed &middot; Fallback: DuckDuckGo)</span>";
  } else {
    b << "<span class='pill'><span class='dot dot-warn'></span>Lethe Offline "
         "(Fallback: DuckDuckGo)</span>";
  }

  b << "<span class='pill'>Titan Shield: "
    << (ctx->config->adblock_enabled ? "ON" : "OFF") << " ("
    << ctx->adblock->rule_count() << " DFA rules)</span>"
    << "<span class='pill'>UI Shell RSS: " << read_self_rss_mb() << " MB</span>"
    << "<span class='pill'>Tab Sleep: "
    << (ctx->config->tab_sleep_minutes > 0
            ? std::to_string(ctx->config->tab_sleep_minutes) + "m"
            : "Off")
    << "</span></div></div>";

  // Speed Dial from Bookmarks Bar + Top Sites
  auto bookmarks = ctx->db->list_bookmarks("Bookmarks Bar");
  if (!bookmarks.empty()) {
    b << "<div class='card'><h2>Quick Access</h2><div class='grid'>";
    for (const auto &bm : bookmarks) {
      b << "<a class='tile' href='" << html_escape(bm.url) << "'>"
        << "<div class='tile-title'>" << html_escape(bm.title) << "</div>"
        << "<div class='tile-url'>" << html_escape(bm.url) << "</div></a>";
    }
    b << "</div></div>";
  }

  auto top = ctx->db->top_sites(8);
  if (!top.empty()) {
    b << "<div class='card'><h2>Most Visited</h2><div class='grid'>";
    for (const auto &h : top) {
      b << "<a class='tile' href='" << html_escape(h.url) << "'>"
        << "<div class='tile-title'>"
        << html_escape(h.title.empty() ? h.url : h.title) << "</div>"
        << "<div class='tile-url'>" << html_escape(h.url) << "</div></a>";
    }
    b << "</div></div>";
  }

  b << "<div class='nav-links'>"
    << "<a class='btn btn-ghost' href='titan://bookmarks'>Bookmarks</a>"
    << "<a class='btn btn-ghost' href='titan://history'>History</a>"
    << "<a class='btn btn-ghost' href='titan://downloads'>Downloads</a>"
    << "<a class='btn btn-ghost' href='titan://lethe'>Lethe Status</a>"
    << "<a class='btn btn-ghost' href='titan://settings'>Settings</a>"
    << "</div>";

  return page_shell("New Tab", pal, b.str());
}

static std::string render_history(InternalPageContext *ctx,
                                  const ThemePalette &pal,
                                  const std::string &query) {
  auto items = query.empty() ? ctx->db->recent_history(150)
                             : ctx->db->search_history(query, 150);
  std::ostringstream b;
  b << "<h1><span>History</span><span>"
    << "<a class='btn btn-ghost' href='titan://newtab'>New Tab</a> "
    << "<a class='btn btn-danger' href='titan://action/clear-history'>Clear "
       "History</a>"
    << "</span></h1>"
    << "<form class='search-box' method='GET' action='titan://history' "
       "style='margin-bottom:16px;'>"
    << "<input type='text' name='q' value='" << html_escape(query)
    << "' placeholder='Filter history...'>"
    << "<button class='btn' type='submit'>Filter</button></form>"
    << "<div class='card'>";

  if (items.empty()) {
    b << "<div class='meta'>No history entries yet.</div>";
  } else {
    for (const auto &h : items) {
      b << "<div class='row'><div>"
        << "<a href='" << html_escape(h.url) << "'>"
        << html_escape(h.title.empty() ? h.url : h.title) << "</a>"
        << "<div class='meta'>" << html_escape(h.url) << "</div></div>"
        << "<div class='meta'>" << format_time(h.last_visit)
        << " &middot; <a href='titan://action/del-history?id=" << h.id
        << "'>Remove</a></div></div>";
    }
  }
  b << "</div>";
  return page_shell("History", pal, b.str());
}

static std::string render_bookmarks(InternalPageContext *ctx,
                                    const ThemePalette &pal) {
  auto items = ctx->db->list_bookmarks();
  std::ostringstream b;
  b << "<h1><span>Bookmarks</span><a class='btn btn-ghost' "
       "href='titan://newtab'>New Tab</a></h1>"
    << "<div class='card'>";
  if (items.empty()) {
    b << "<div class='meta'>No bookmarks saved yet. Press Ctrl+D on any page "
         "to bookmark it.</div>";
  } else {
    for (const auto &bm : items) {
      b << "<div class='row'><div>"
        << "<a href='" << html_escape(bm.url) << "'>" << html_escape(bm.title)
        << "</a>"
        << "<div class='meta'>" << html_escape(bm.url) << " &middot; "
        << html_escape(bm.folder) << "</div></div>"
        << "<a class='btn btn-ghost' href='titan://action/del-bookmark?id="
        << bm.id << "'>Delete</a></div>";
    }
  }
  b << "</div>";
  return page_shell("Bookmarks", pal, b.str());
}

static std::string render_downloads(InternalPageContext *ctx,
                                    const ThemePalette &pal) {
  auto items = ctx->db->recent_downloads(100);
  std::ostringstream b;
  b << "<h1><span>Downloads</span><span>"
    << "<a class='btn btn-ghost' href='titan://newtab'>New Tab</a> "
    << "<a class='btn btn-danger' href='titan://action/clear-downloads'>Clear "
       "List</a>"
    << "</span></h1><div class='card'>";
  if (items.empty()) {
    b << "<div class='meta'>No downloads yet. Files save to "
      << html_escape(ctx->config->download_dir) << "</div>";
  } else {
    for (const auto &d : items) {
      b << "<div class='row'><div><strong>" << html_escape(d.filename)
        << "</strong>"
        << "<div class='meta'>" << html_escape(d.destination) << "</div></div>"
        << "<div class='meta'>" << format_bytes(d.total_bytes) << " &middot; "
        << html_escape(d.state) << " &middot; " << format_time(d.created_at)
        << "</div></div>";
    }
  }
  b << "</div>";
  return page_shell("Downloads", pal, b.str());
}

static std::string render_lethe_page(InternalPageContext *ctx,
                                     const ThemePalette &pal,
                                     bool autostart = false) {
  const auto &st = ctx->lethe->status();
  std::ostringstream b;
  if (autostart && !st.online && st.binary_found) {
    b << "<meta http-equiv='refresh' content='1;url=titan://lethe?autostart=1'>";
  } else if (autostart && st.online) {
    b << "<meta http-equiv='refresh' content='0;url=" << html_escape(st.base_url) << "/'>";
  }
  b << "<h1><span>Lethe Metasearch Engine</span><span>"
    << "<a class='btn btn-ghost' href='titan://newtab'>New Tab</a> ";
  if (st.online) {
    b << "<a class='btn' href='" << html_escape(st.base_url)
      << "/'>Open Lethe UI</a>";
  } else {
    b << "<a class='btn' href='titan://lethe?autostart=1'>Retry Lethe</a>";
  }
  b << "</span></h1>";

  if (!st.online) {
    b << "<div class='card' style='border-color:var(--warn);'>"
      << "<h2>" << (st.binary_found ? "Starting Lethe Sidecar" : "Lethe Binary Not Installed") << "</h2>"
      << "<p class='meta' style='font-size:13px;color:var(--mid);margin:0 0 14px;'>";
    if (st.binary_found) {
      b << "Waiting for Lethe on <code>" << html_escape(st.base_url)
        << "</code>. This page refreshes automatically once ready, or search below using DuckDuckGo fallback.";
    } else {
      b << "The native Rust binary <code>/usr/local/bin/lethe</code> is missing, so <code>"
        << html_escape(st.base_url)
        << "</code> is unreachable and Omnibox searches fall back to DuckDuckGo.<br><br>"
        << "Install Cargo/Rust and build from the repo root:<br>"
        << "<code>sudo pacman -S --needed rust &amp;&amp; ./scripts/build-staged.sh</code></p>";
    }
    b << "<form class='search-box' style='margin-top:12px;' method='GET' action='titan://search'>"
      << "<input type='text' name='q' placeholder='Search immediately via fallback engine...'>"
      << "<button class='btn' type='submit'>Search</button></form></div>";
  }

  b << "<div class='card'><h2>Live Sidecar Telemetry</h2>"
    << "<div class='row'><span>Status</span><strong>"
    << (st.online ? "Online" : "Offline (Fallback Active)") << "</strong></div>"
    << "<div class='row'><span>Endpoint</span><span>"
    << html_escape(st.base_url) << "</span></div>"
    << "<div class='row'><span>Managed Sidecar</span><span>"
    << (st.managed_by_browser ? "Spawned by Titan Browser"
                              : "External / Systemd")
    << "</span></div>"
    << "<div class='row'><span>Binary Detected</span><span>"
    << (st.binary_found
            ? "Yes"
            : "Not found in PATH (build with cargo build --release)")
    << "</span></div>"
    << "<div class='row'><span>Egress Mode</span><span>"
    << html_escape(st.egress) << "</span></div>"
    << "<div class='row'><span>Cache Usage</span><span>"
    << format_bytes(static_cast<int64_t>(st.cache_bytes)) << " ("
    << st.cache_entries << " entries)</span></div>"
    << "<div class='row'><span>Lethe Adblock</span><span>" << st.adblock_rules
    << " rules &middot; " << st.adblock_blocked << " blocked</span></div>";

  b << "<div class='row'><span>Active Engines</span><span>";
  if (st.engines.empty()) {
    b << "None reported";
  } else {
    for (size_t i = 0; i < st.engines.size(); ++i) {
      if (i > 0)
        b << ", ";
      b << html_escape(st.engines[i]);
    }
  }
  b << "</span></div></div>";
  return page_shell("Lethe Metasearch", pal, b.str());
}

static std::string render_settings(InternalPageContext *ctx,
                                   const ThemePalette &pal, bool saved) {
  const auto &c = *ctx->config;
  auto opt = [&](const std::string &val, const std::string &label,
                 const std::string &cur) {
    return "<option value='" + val + "'" + (val == cur ? " selected" : "") +
           ">" + label + "</option>";
  };
  auto chk = [&](const char *name, bool v) {
    return std::string("<input type='checkbox' name='") + name + "' value='1'" +
           (v ? " checked" : "") + ">";
  };

  std::ostringstream b;
  b << "<h1><span>Settings</span><a class='btn btn-ghost' "
       "href='titan://newtab'>New Tab</a></h1>";
  if (saved) {
    b << "<div class='card' "
         "style='border-color:var(--ok);color:var(--ok);'>Settings saved and "
         "applied.</div>";
  }
  b << "<form method='GET' action='titan://action/save-settings'>"
    << "<div class='card'><h2>Search &amp; Lethe Metasearch</h2>"
    << "<label><span>Default Search Engine</span><select name='engine'>"
    << opt("lethe", "Lethe Metasearch (Private Local)", c.default_search_engine)
    << opt("ddg", "DuckDuckGo", c.default_search_engine)
    << opt("brave", "Brave Search", c.default_search_engine)
    << opt("wikipedia", "Wikipedia", c.default_search_engine)
    << opt("google", "Google", c.default_search_engine)
    << opt("custom", "Custom URL", c.default_search_engine)
    << "</select></label>"
    << "<label><span>Lethe Server URL</span><input type='text' "
       "name='lethe_url' value='"
    << html_escape(c.lethe_url) << "'></label>"
    << "<label><span>Auto-start Lethe sidecar if offline</span>"
    << chk("lethe_auto", c.lethe_auto_start) << "</label>"
    << "<label><span>Homepage</span><input type='text' name='homepage' value='"
    << html_escape(c.homepage) << "'></label>"
    << "</div>"
    << "<div class='card'><h2>Privacy &amp; Titan Shield</h2>"
    << "<label><span>Native DFA Ad &amp; Tracker Blocker</span>"
    << chk("adblock", c.adblock_enabled) << "</label>"
    << "<label><span>Strip Tracking Params (utm_*, fbclid, gclid)</span>"
    << chk("trackers", c.strip_trackers) << "</label>"
    << "<label><span>Intelligent Tracking Prevention (ITP)</span>"
    << chk("itp", c.itp_enabled) << "</label>"
    << "<label><span>Restore Open Tabs on Startup</span>"
    << chk("restore", c.restore_session) << "</label>"
    << "</div>"
    << "<div class='card'><h2>Performance &amp; RAM Saver</h2>"
    << "<label><span>Sleep Idle Background Tabs (minutes, 0 = "
       "off)</span><input type='number' min='0' max='240' name='sleep_min' "
       "value='"
    << c.tab_sleep_minutes << "'></label>"
    << "<label><span>Per-Tab WebProcess Soft RAM Cap (MB)</span><input "
       "type='number' min='128' max='2048' name='ram_mb' value='"
    << c.max_process_ram_mb << "'></label>"
    << "<label><span>Theme</span><select name='theme'>"
    << opt("auto", "Auto (Sync ArchTitan OS)", c.theme_mode)
    << opt("dark", "Spatial Obsidian (Dark)", c.theme_mode)
    << opt("light", "Spatial Daylight (Light)", c.theme_mode)
    << "</select></label>"
    << "<label><span>Show Bookmarks Bar</span>"
    << chk("bm_bar", c.show_bookmarks_bar) << "</label>"
    << "</div>"
    << "<div style='display:flex;gap:12px;'>"
    << "<button class='btn' type='submit'>Save Settings</button>"
    << "<a class='btn btn-danger' href='titan://action/clear-all'>Clear All "
       "Browsing Data</a>"
    << "</div></form>";

  return page_shell("Settings", pal, b.str());
}

static void finish_html(WebKitURISchemeRequest *req, const std::string &html) {
  GInputStream *stream = g_memory_input_stream_new_from_data(
      g_memdup2(html.data(), html.size()), static_cast<gssize>(html.size()),
      g_free);
  webkit_uri_scheme_request_finish(req, stream,
                                   static_cast<gint64>(html.size()),
                                   "text/html; charset=utf-8");
  g_object_unref(stream);
}

static void handle_titan_scheme(WebKitURISchemeRequest *req,
                                gpointer user_data) {
  auto *ctx = static_cast<InternalPageContext *>(user_data);
  const char *raw_uri = webkit_uri_scheme_request_get_uri(req);
  std::string uri = raw_uri ? raw_uri : "titan://newtab";
  const auto params = parse_query(uri);

  // Extract host/path without query
  std::string path = uri;
  if (path.rfind("titan://", 0) == 0)
    path = path.substr(8);
  auto qpos = path.find('?');
  if (qpos != std::string::npos)
    path = path.substr(0, qpos);
  while (!path.empty() && path.back() == '/')
    path.pop_back();

  const ThemePalette pal = load_archtitan_theme(ctx->config->theme_mode);

  if (path == "search") {
    auto it = params.find("q");
    std::string q = (it != params.end()) ? it->second : "";
    if (!q.empty()) {
      std::string target =
          ctx->config->build_search_url(q, ctx->lethe->is_online());
      std::string redir = "<!DOCTYPE html><html><head><meta "
                          "http-equiv='refresh' content='0;url=" +
                          html_escape(target) + "'></head><body></body></html>";
      finish_html(req, redir);
      return;
    }
    finish_html(req, render_newtab(ctx, pal));
    return;
  }

  if (path == "history") {
    auto it = params.find("q");
    finish_html(req,
                render_history(ctx, pal, it != params.end() ? it->second : ""));
    return;
  }
  if (path == "bookmarks") {
    finish_html(req, render_bookmarks(ctx, pal));
    return;
  }
  if (path == "downloads") {
    finish_html(req, render_downloads(ctx, pal));
    return;
  }
  if (path == "lethe") {
    ctx->lethe->probe_now();
    const bool autostart = params.count("autostart") > 0;
    if (autostart && ctx->lethe->is_online()) {
      std::string redir = "<!DOCTYPE html><html><head><meta "
                          "http-equiv='refresh' content='0;url=" +
                          html_escape(ctx->lethe->base_url() + "/") +
                          "'></head><body></body></html>";
      finish_html(req, redir);
      return;
    }
    finish_html(req, render_lethe_page(ctx, pal, autostart));
    return;
  }
  if (path == "settings") {
    finish_html(req, render_settings(ctx, pal, params.count("saved") > 0));
    return;
  }

  // Internal actions
  if (path == "action/clear-history") {
    ctx->db->clear_history();
    finish_html(req, render_history(ctx, pal, ""));
    return;
  }
  if (path == "action/del-history") {
    if (auto it = params.find("id"); it != params.end()) {
      ctx->db->delete_history_entry(std::atoll(it->second.c_str()));
    }
    finish_html(req, render_history(ctx, pal, ""));
    return;
  }
  if (path == "action/del-bookmark") {
    if (auto it = params.find("id"); it != params.end()) {
      ctx->db->remove_bookmark_by_id(std::atoll(it->second.c_str()));
      if (ctx->on_config_changed)
        ctx->on_config_changed();
    }
    finish_html(req, render_bookmarks(ctx, pal));
    return;
  }
  if (path == "action/clear-downloads") {
    ctx->db->clear_downloads();
    finish_html(req, render_downloads(ctx, pal));
    return;
  }
  if (path == "action/clear-all") {
    ctx->db->clear_history();
    ctx->db->clear_downloads();
    if (ctx->on_clear_data)
      ctx->on_clear_data();
    finish_html(req, render_settings(ctx, pal, true));
    return;
  }
  if (path == "action/save-settings") {
    if (auto it = params.find("engine"); it != params.end())
      ctx->config->default_search_engine = it->second;
    if (auto it = params.find("lethe_url");
        it != params.end() && !it->second.empty())
      ctx->config->lethe_url = it->second;
    if (auto it = params.find("homepage");
        it != params.end() && !it->second.empty())
      ctx->config->homepage = it->second;
    if (auto it = params.find("theme"); it != params.end())
      ctx->config->theme_mode = it->second;
    if (auto it = params.find("sleep_min"); it != params.end())
      ctx->config->tab_sleep_minutes =
          std::max(0, std::atoi(it->second.c_str()));
    if (auto it = params.find("ram_mb"); it != params.end())
      ctx->config->max_process_ram_mb =
          std::clamp(std::atoi(it->second.c_str()), 128, 2048);

    ctx->config->lethe_auto_start = params.count("lethe_auto") > 0;
    ctx->config->adblock_enabled = params.count("adblock") > 0;
    ctx->config->strip_trackers = params.count("trackers") > 0;
    ctx->config->itp_enabled = params.count("itp") > 0;
    ctx->config->restore_session = params.count("restore") > 0;
    ctx->config->show_bookmarks_bar = params.count("bm_bar") > 0;

    ctx->config->save();
    if (ctx->on_config_changed)
      ctx->on_config_changed();
    const ThemePalette updated_pal =
        load_archtitan_theme(ctx->config->theme_mode);
    finish_html(req, render_settings(ctx, updated_pal, true));
    return;
  }

  finish_html(req, render_newtab(ctx, pal));
}

void register_titan_scheme(WebKitWebContext *context,
                           InternalPageContext *ctx) {
  webkit_web_context_register_uri_scheme(context, "titan", handle_titan_scheme,
                                         ctx, nullptr);
  WebKitSecurityManager *sec = webkit_web_context_get_security_manager(context);
  webkit_security_manager_register_uri_scheme_as_secure(sec, "titan");
  webkit_security_manager_register_uri_scheme_as_local(sec, "titan");
}

} // namespace titan
