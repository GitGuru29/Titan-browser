#include "adblock.h"
#include "app_config.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <unordered_set>
#include <vector>

namespace titan {

namespace fs = std::filesystem;
using json = nlohmann::json;

// Curated built-in ad/tracker list synced with Lethe's lethe-adblock DEFAULT_RULES
// plus major telemetry/ad-script/cookie-nag domains for full web browsing.
static const char* kBuiltinRules = R"RULES(
! Synced with Lethe lethe-adblock DEFAULT_RULES
||doubleclick.net^
||adservice.google.com^
||googlesyndication.com^
||googleadservices.com^
||pagead2.googlesyndication.com^
||amazon-adsystem.com^
||adsystem.com^
||taboola.com^
||outbrain.com^
||criteo.com^
||criteo.net^
||pubmatic.com^
||rubiconproject.com^
||openx.net^
||adnxs.com^
||appnexus.com^
||adsrvr.org^
||advertising.com^
||media.net^
||scorecardresearch.com^
||quantserve.com^
||moatads.com^
||adsymptotic.com^
||revcontent.com^
||mgid.com^
||zemanta.com^
||sharethrough.com^
||triplelift.com^
||indexexchange.com^
||casalemedia.com^
||bidswitch.net^
||smartadserver.com^
||adform.net^
||yieldmo.com^
||sovrn.com^
||33across.com^
||undertone.com^
||teads.tv^
||spotxchange.com^
||chartbeat.com^
||hotjar.com^
||segment.io^
||mixpanel.com^
||amplitude.com^
||branch.io^
||adjust.com^
||appsflyer.com^
||kochava.com^
||singular.net^
||omtrdc.net^
||demdex.net^
||bluekai.com^
||krxd.net^
||rlcdn.com^
||exelator.com^
||eyeota.net^
||lotame.com^
||liveramp.com^
||crwdcntrl.net^
||narrative.io^
||clickserve.dartsearch.net^
||an.yandex.ru^
||mc.yandex.ru^
||ads.yahoo.com^
||analytics.twitter.com^
||ads-twitter.com^
||pixel.facebook.com^
||connect.facebook.net^
||bat.bing.com^
! Extended web telemetry, ads & crypto-miners
||google-analytics.com^
||googletagmanager.com^
||googletagservices.com^
||stats.g.doubleclick.net^
||ad.doubleclick.net^
||static.ads-twitter.com^
||clarity.ms^
||fullstory.com^
||mouseflow.com^
||crazyegg.com^
||newrelic.com^
||bam.nr-data.net^
||sentry-cdn.com^
||ads.linkedin.com^
||px.ads.linkedin.com^
||ads.pinterest.com^
||ct.pinterest.com^
||analytics.tiktok.com^
||ads.reddit.com^
||alb.reddit.com^
||events.redditmedia.com^
||ad.mail.ru^
||top-fwz1.mail.ru^
||coinhive.com^
||coin-hive.com^
||cryptoloot.pro^
||minero.cc^
||popads.net^
||popcash.net^
||propellerads.com^
||adsterra.com^
||exoclick.com^
||juicyads.com^
||trafficjunky.net^
||zedo.com^
||2mdn.net^
||serving-sys.com^
||flashtalking.com^
||innovid.com^
||doubleverify.com^
||adsafeprotected.com^
||imrworldwide.com^
||agkn.com^
||tapad.com^
||turn.com^
||mathtag.com^
||rfihub.com^
||tidaltv.com^
||tremorhub.com^
||gumgum.com^
||kargo.com^
||nativo.com^
||dianomi.com^
||plista.com^
||ligatus.com^
||adroll.com^
||perfectaudience.com^
||steelhousemedia.com^
||chango.com^
||pippio.com^
||id5-sync.com^
||prebid.org^
||c.amazon-adsystem.com^
||aax.amazon-adsystem.com^
||fls-na.amazon.com^
)RULES";

AdblockEngine::AdblockEngine() = default;

AdblockEngine::~AdblockEngine() {
    if (filter_) {
        webkit_user_content_filter_unref(filter_);
        filter_ = nullptr;
    }
    if (store_) {
        g_object_unref(store_);
        store_ = nullptr;
    }
}

static std::string trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

static std::string escape_regex_host(const std::string& host) {
    std::string out;
    out.reserve(host.size() + 8);
    for (char c : host) {
        if (c == '.' || c == '+' || c == '?' || c == '*' || c == '[' || c == ']' ||
            c == '(' || c == ')' || c == '{' || c == '}' || c == '^' || c == '$' || c == '\\') {
            out.push_back('\\');
        }
        out.push_back(c);
    }
    return out;
}

static void parse_rule_stream(std::istream& in,
                              std::unordered_set<std::string>& block_domains,
                              std::unordered_set<std::string>& allow_domains) {
    std::string line;
    while (std::getline(in, line)) {
        std::string s = trim(line);
        if (s.empty() || s[0] == '!' || s[0] == '#' || s[0] == '[') continue;

        bool is_exception = false;
        if (s.rfind("@@", 0) == 0) {
            is_exception = true;
            s = s.substr(2);
        }

        // Hosts file format: "0.0.0.0 domain" or "127.0.0.1 domain"
        if (s.rfind("0.0.0.0 ", 0) == 0 || s.rfind("127.0.0.1 ", 0) == 0) {
            std::istringstream iss(s);
            std::string ip, host;
            iss >> ip >> host;
            if (!host.empty() && host != "localhost" && host.find('.') != std::string::npos) {
                std::transform(host.begin(), host.end(), host.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                block_domains.insert(host);
            }
            continue;
        }

        // ABP domain rule: "||domain.tld^" (ignore complex option modifiers for now)
        if (s.rfind("||", 0) == 0) {
            std::string dom = s.substr(2);
            auto cut = dom.find_first_of("^/$");
            if (cut != std::string::npos) dom = dom.substr(0, cut);
            if (!dom.empty() && dom.find('.') != std::string::npos &&
                dom.find('*') == std::string::npos) {
                std::transform(dom.begin(), dom.end(), dom.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (is_exception) {
                    allow_domains.insert(dom);
                } else {
                    block_domains.insert(dom);
                }
            }
        }
    }
}

std::string AdblockEngine::build_webkit_filter_json(size_t& out_count) const {
    std::unordered_set<std::string> block_domains;
    std::unordered_set<std::string> allow_domains;

    {
        std::istringstream builtin(kBuiltinRules);
        parse_rule_stream(builtin, block_domains, allow_domains);
    }

    // Optional user custom rules file: ~/.config/titan-browser/adblock.txt
    const auto custom_path = BrowserConfig::config_dir() / "adblock.txt";
    if (fs::exists(custom_path)) {
        std::ifstream f(custom_path);
        if (f.good()) {
            parse_rule_stream(f, block_domains, allow_domains);
        }
    }

    json rules = json::array();

    // Block all third-party/network requests to blocked domains
    for (const auto& dom : block_domains) {
        if (allow_domains.count(dom)) continue;
        // Safari/WebKit Content Blocker regex: matches http(s)://(sub.)domain(:port)?(/|$)
        const std::string regex = "^https?://([^/]+\\.)?" + escape_regex_host(dom) + "[:/]?";
        rules.push_back({
            {"trigger", {
                {"url-filter", regex},
                {"load-type", json::array({"third-party"})}
            }},
            {"action", {
                {"type", "block"}
            }}
        });
    }

    // Also block known search ad click-redirectors even on first-party
    const char* redirectors[] = {
        "^https?://([^/]+\\.)?doubleclick\\.net/",
        "^https?://([^/]+\\.)?googleadservices\\.com/",
        "^https?://([^/]+\\.)?googlesyndication\\.com/",
        "^https?://([^/]+\\.)?google\\.com/aclk",
        "^https?://([^/]+\\.)?bing\\.com/aclick",
        "^https?://([^/]+\\.)?duckduckgo\\.com/y\\.js",
    };
    for (const char* pat : redirectors) {
        rules.push_back({
            {"trigger", {{"url-filter", pat}}},
            {"action", {{"type", "block"}}}
        });
    }

    // Cosmetic hiding for common ad containers
    rules.push_back({
        {"trigger", {{"url-filter", ".*"}}},
        {"action", {
            {"type", "css-display-none"},
            {"selector", ".adsbygoogle, ins.adsbygoogle, [id^='google_ads_iframe'], .taboola-container, #taboola-below-article-thumbnails, .OUTBRAIN"}
        }}
    });

    // Explicit exceptions
    for (const auto& dom : allow_domains) {
        const std::string regex = "^https?://([^/]+\\.)?" + escape_regex_host(dom) + "[:/]?";
        rules.push_back({
            {"trigger", {{"url-filter", regex}}},
            {"action", {{"type", "ignore-previous-rules"}}}
        });
    }

    out_count = rules.size();
    return rules.dump();
}

void AdblockEngine::initialize(const std::string& filter_store_dir, ReadyCallback on_ready) {
    on_ready_ = std::move(on_ready);
    store_dir_ = filter_store_dir;
    try {
        fs::create_directories(filter_store_dir);
    } catch (...) {}

    if (store_) {
        g_object_unref(store_);
    }
    store_ = webkit_user_content_filter_store_new(filter_store_dir.c_str());

    // Fast path: if cached compiled DFA bytecode exists and is newer than any custom adblock.txt,
    // load it directly (~43 KB mmap) to skip regex-to-DFA compilation and save startup RAM.
    const fs::path cached_bin = fs::path(filter_store_dir) / "ContentRuleList-titan-shield-v1";
    const fs::path custom_path = BrowserConfig::config_dir() / "adblock.txt";
    bool cache_fresh = fs::exists(cached_bin);
    if (cache_fresh && fs::exists(custom_path)) {
        std::error_code ec;
        if (fs::last_write_time(custom_path, ec) > fs::last_write_time(cached_bin, ec)) {
            cache_fresh = false;
        }
    }

    // Count rules cheaply without compiling JSON when loading cached bytecode
    std::unordered_set<std::string> bdom, adom;
    {
        std::istringstream builtin(kBuiltinRules);
        parse_rule_stream(builtin, bdom, adom);
    }
    if (fs::exists(custom_path)) {
        std::ifstream f(custom_path);
        if (f.good()) parse_rule_stream(f, bdom, adom);
    }
    rule_count_ = bdom.size() + 7;

    if (cache_fresh) {
        webkit_user_content_filter_store_load(
            store_, "titan-shield-v1", nullptr, on_filter_loaded, this);
    } else {
        compile_and_save();
    }
}

void AdblockEngine::compile_and_save() {
    size_t count = 0;
    std::string filter_json = build_webkit_filter_json(count);
    rule_count_ = count;

    GBytes* source = g_bytes_new(filter_json.data(), filter_json.size());
    webkit_user_content_filter_store_save(
        store_, "titan-shield-v1", source, nullptr, on_filter_saved, this);
    g_bytes_unref(source);
}

void AdblockEngine::on_filter_loaded(GObject* source, GAsyncResult* res, gpointer user_data) {
    auto* self = static_cast<AdblockEngine*>(user_data);
    GError* err = nullptr;
    WebKitUserContentFilter* loaded = webkit_user_content_filter_store_load_finish(
        WEBKIT_USER_CONTENT_FILTER_STORE(source), res, &err);
    if (err || !loaded) {
        if (err) g_error_free(err);
        self->compile_and_save();
        return;
    }
    if (self->filter_) webkit_user_content_filter_unref(self->filter_);
    self->filter_ = loaded;
    if (self->on_ready_) {
        self->on_ready_(self->rule_count_);
    }
}

void AdblockEngine::on_filter_saved(GObject* source, GAsyncResult* res, gpointer user_data) {
    auto* self = static_cast<AdblockEngine*>(user_data);
    GError* err = nullptr;
    WebKitUserContentFilter* compiled = webkit_user_content_filter_store_save_finish(
        WEBKIT_USER_CONTENT_FILTER_STORE(source), res, &err);
    if (err) {
        g_warning("Titan Shield filter compile warning: %s", err->message);
        g_error_free(err);
    }
    if (compiled) {
        if (self->filter_) webkit_user_content_filter_unref(self->filter_);
        self->filter_ = compiled;
        if (self->on_ready_) {
            self->on_ready_(self->rule_count_);
        }
    }
}

void AdblockEngine::apply_to(WebKitUserContentManager* manager, bool enabled) const {
    if (!manager) return;
    webkit_user_content_manager_remove_all_filters(manager);
    if (enabled && filter_) {
        webkit_user_content_manager_add_filter(manager, filter_);
    }
}

std::string AdblockEngine::strip_tracking_params(const std::string& url, bool* stripped_any) {
    if (stripped_any) *stripped_any = false;
    auto qpos = url.find('?');
    if (qpos == std::string::npos) return url;

    auto fpos = url.find('#', qpos);
    std::string base = url.substr(0, qpos);
    std::string query = (fpos == std::string::npos)
        ? url.substr(qpos + 1)
        : url.substr(qpos + 1, fpos - qpos - 1);
    std::string frag = (fpos == std::string::npos) ? "" : url.substr(fpos);

    static const std::unordered_set<std::string> kTrackers = {
        "fbclid", "gclid", "dclid", "gbraid", "wbraid", "msclkid",
        "mc_cid", "mc_eid", "igshid", "yclid", "twclid", "ttclid",
        "li_fat_id", "_hsenc", "_hsmi", "mkt_tok", "ref_src", "ref_url",
        "si", "spm", "vero_id", "oly_anon_id", "oly_enc_id", "rb_clickid",
        "s_cid", "wickedid", "hsa_cam", "hsa_grp", "hsa_mt", "hsa_src",
        "hsa_ad", "hsa_acc", "hsa_net", "hsa_ver", "hsa_la", "hsa_ol", "hsa_kw"
    };

    std::vector<std::string> kept;
    std::istringstream iss(query);
    std::string part;
    bool removed = false;

    while (std::getline(iss, part, '&')) {
        if (part.empty()) continue;
        auto eq = part.find('=');
        std::string key = (eq == std::string::npos) ? part : part.substr(0, eq);
        std::string lower = key;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        bool is_tracker = (lower.rfind("utm_", 0) == 0) || kTrackers.count(lower) > 0;
        if (is_tracker) {
            removed = true;
        } else {
            kept.push_back(part);
        }
    }

    if (!removed) return url;
    if (stripped_any) *stripped_any = true;

    std::string result = base;
    if (!kept.empty()) {
        result.push_back('?');
        for (size_t i = 0; i < kept.size(); ++i) {
            if (i > 0) result.push_back('&');
            result += kept[i];
        }
    }
    result += frag;
    return result;
}

} // namespace titan

