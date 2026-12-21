//! Axum web layer: server-rendered UI, SSE streaming API and health endpoint.

mod media;

use std::convert::Infallible;
use std::sync::Arc;
use std::time::Duration;

use async_stream::stream;
use axum::extract::{Query as QueryParams, Request, State};
use axum::http::{header, HeaderValue};
use axum::middleware::{self, Next};
use axum::response::sse::{Event, KeepAlive, Sse};
use axum::response::{Html, IntoResponse, Response};
use axum::routing::get;
use axum::{Json, Router};
use futures::Stream;
use lethe_adblock::AdblockEngine;
use lethe_cache::Cache;
use lethe_config::{Config, EgressMode, SafeSearch as ConfigSafeSearch};
use lethe_core::{
    execute, BreakerRegistry, Engine, EngineStat, FusedHit, Query as CoreQuery, RateLimiter,
    SafeSearch, SearchCtx, SearchEvent, SearchOutcome,
};
use lethe_http::HttpClient;
use maud::{html, Markup, DOCTYPE};
use serde::Deserialize;
use tokio::sync::{mpsc, Semaphore};
use tokio_util::sync::CancellationToken;

type SharedEngines = Arc<tokio::sync::RwLock<Arc<Vec<Arc<dyn Engine>>>>>;

#[derive(Clone)]
pub struct AppState {
    pub config: Arc<Config>,
    engines: SharedEngines,
    pub http: Arc<HttpClient>,
    pub cache: Arc<Cache>,
    pub breakers: Arc<BreakerRegistry>,
    pub limit: Arc<Semaphore>,
    pub rate: Arc<RateLimiter>,
    pub adblock: Arc<AdblockEngine>,
}

impl AppState {
    #[allow(clippy::too_many_arguments)]
    pub fn new(
        config: Arc<Config>,
        engines: Arc<Vec<Arc<dyn Engine>>>,
        http: Arc<HttpClient>,
        cache: Arc<Cache>,
        breakers: Arc<BreakerRegistry>,
        limit: Arc<Semaphore>,
        rate: Arc<RateLimiter>,
        adblock: Arc<AdblockEngine>,
    ) -> Self {
        Self {
            config,
            engines: Arc::new(tokio::sync::RwLock::new(engines)),
            http,
            cache,
            breakers,
            limit,
            rate,
            adblock,
        }
    }

    pub async fn snapshot(&self) -> (Arc<Config>, Arc<Vec<Arc<dyn Engine>>>) {
        let engines = self.engines.read().await.clone();
        (self.config.clone(), engines)
    }

    /// Reload engine enable/disable and weights from config file. Other process-level
    /// settings (bind, egress, cache sizing, breakers, rate limits, adblock rules) require restart.
    pub async fn reload_from_path(&self, path: &str) -> Result<ReloadSummary, String> {
        let config = lethe_config::load(path).map_err(|e| e.to_string())?;
        let engines = Arc::new(lethe_engines::build_engines(&config));
        let engine_ids: Vec<String> = engines.iter().map(|e| e.id().to_string()).collect();
        let mut guard = self.engines.write().await;
        *guard = engines;
        Ok(ReloadSummary { engine_ids })
    }
}

#[derive(Debug, Clone)]
pub struct ReloadSummary {
    pub engine_ids: Vec<String>,
}

pub fn router(state: AppState) -> Router {
    Router::new()
        .route("/", get(index))
        .route("/search", get(search_ssr))
        .route("/api/search/stream", get(search_sse))
        .route("/proxy/media", get(media::proxy_media))
        .route("/opensearch.xml", get(opensearch))
        .route("/healthz", get(health))
        .route("/static/app.css", get(stylesheet))
        .route("/static/app.js", get(script))
        .layer(middleware::from_fn(security_headers))
        .with_state(state)
}

/// Spawn a Unix SIGHUP listener that reloads config (engine enable/disable + weights) from `path`.
/// Only fields that can be applied safely at runtime are swapped (config + engine set). Bind/proxy/cache
/// sizing and other process-level settings still require a restart.
#[cfg(unix)]
pub fn spawn_sighup_reload(state: AppState, path: String) {
    tokio::spawn(async move {
        use tokio::signal::unix::{signal, SignalKind};
        let mut hup = match signal(SignalKind::hangup()) {
            Ok(s) => s,
            Err(e) => {
                tracing::warn!(error = %e, "failed to install SIGHUP handler; hot-reload disabled");
                return;
            }
        };
        loop {
            if hup.recv().await.is_none() {
                break;
            }
            match state.reload_from_path(&path).await {
                Ok(summary) => {
                    tracing::warn!(engines = ?summary.engine_ids, path = %path, "reloaded config on SIGHUP");
                }
                Err(e) => {
                    tracing::warn!(error = %e, path = %path, "SIGHUP config reload failed; keeping previous config");
                }
            }
        }
    });
}

#[cfg(not(unix))]
pub fn spawn_sighup_reload(_state: AppState, _path: String) {}

const CSP: &str = "default-src 'self'; base-uri 'none'; form-action 'self'; \
                   frame-ancestors 'none'; img-src 'self' data:; style-src 'self'; \
                   script-src 'self'; connect-src 'self'; object-src 'none'";

async fn security_headers(request: Request, next: Next) -> Response {
    let mut response = next.run(request).await;
    let headers = response.headers_mut();
    headers.insert(
        header::CONTENT_SECURITY_POLICY,
        HeaderValue::from_static(CSP),
    );
    headers.insert(
        header::REFERRER_POLICY,
        HeaderValue::from_static("no-referrer"),
    );
    headers.insert(
        header::X_CONTENT_TYPE_OPTIONS,
        HeaderValue::from_static("nosniff"),
    );
    headers.insert(
        header::HeaderName::from_static("permissions-policy"),
        HeaderValue::from_static("interest-cohort=()"),
    );
    headers.insert(
        header::HeaderName::from_static("cross-origin-opener-policy"),
        HeaderValue::from_static("same-origin"),
    );
    response
}

#[derive(Debug, Deserialize)]
struct SearchParams {
    q: Option<String>,
    engines: Option<String>,
    page: Option<u32>,
}

fn build_query(
    config: &Config,
    engines: &[Arc<dyn Engine>],
    params: &SearchParams,
) -> Option<CoreQuery> {
    let raw = params.q.as_deref().unwrap_or("").trim();
    if raw.is_empty() {
        return None;
    }
    let raw: String = raw.chars().take(config.search.max_query_len).collect();

    let available: Vec<String> = engines.iter().map(|e| e.id().to_string()).collect();

    let mut ids: Vec<String> = match &params.engines {
        Some(list) => list
            .split(',')
            .map(str::trim)
            .filter(|s| !s.is_empty())
            .filter(|s| available.iter().any(|a| a == s))
            .map(str::to_string)
            .collect(),
        None => Vec::new(),
    };
    if ids.is_empty() {
        ids = available;
    }
    ids.truncate(config.search.max_engines);

    let safe = match config.search.safe_search {
        ConfigSafeSearch::Off => SafeSearch::Off,
        ConfigSafeSearch::Moderate => SafeSearch::Moderate,
        ConfigSafeSearch::Strict => SafeSearch::Strict,
    };

    let page = params.page.unwrap_or(1).max(1);
    Some(CoreQuery::new(raw, ids, page, safe))
}

fn select_engines(engines: &[Arc<dyn Engine>], query: &CoreQuery) -> Vec<Arc<dyn Engine>> {
    engines
        .iter()
        .filter(|e| query.engine_ids.iter().any(|id| id == e.id()))
        .cloned()
        .collect()
}

fn make_ctx(state: &AppState, config: &Config) -> SearchCtx {
    SearchCtx {
        deadline: tokio::time::Instant::now() + Duration::from_millis(config.search.deadline_ms),
        per_engine_timeout: Duration::from_millis(config.search.per_engine_timeout_ms),
        max_hits: config.search.max_hits_per_engine,
        http: state.http.clone(),
        cancel: CancellationToken::new(),
        limit: state.limit.clone(),
        breakers: state.breakers.clone(),
        rate: state.rate.clone(),
        adblock: if config.adblock.enabled && config.adblock.filter_search_results {
            state.adblock.clone()
        } else {
            Arc::new(AdblockEngine::disabled())
        },
    }
}

fn cache_key(_state: &AppState, query: &CoreQuery) -> String {
    let mut hasher = blake3::Hasher::new();
    hasher.update(b"v1\0");
    hasher.update(query.normalized.as_bytes());
    for id in &query.engine_ids {
        hasher.update(b"\0");
        hasher.update(id.as_bytes());
    }
    hasher.update(&query.page.to_le_bytes());
    hasher.finalize().to_hex().to_string()
}

async fn index(State(state): State<AppState>) -> Html<String> {
    let (config, _) = state.snapshot().await;
    Html(render_index(&state, &config, None))
}

async fn search_ssr(
    State(state): State<AppState>,
    QueryParams(params): QueryParams<SearchParams>,
) -> Html<String> {
    let (config, engines_all) = state.snapshot().await;
    let Some(query) = build_query(&config, &engines_all, &params) else {
        return Html(render_index(
            &state,
            &config,
            Some("Enter a query to search."),
        ));
    };
    let raw = query.raw.clone();
    let page = query.page;
    let key = cache_key(&state, &query);
    if !config.privacy.no_cache_mode {
        if let Some(json) = state.cache.get(&key) {
            if let Ok(mut outcome) = serde_json::from_str::<SearchOutcome>(&json) {
                outcome.cached = true;
                return Html(render_results(&state, &config, &raw, page, &outcome));
            }
        }
    }

    let engines = select_engines(&engines_all, &query);
    let ctx = make_ctx(&state, &config);
    let (tx, mut rx) = mpsc::channel::<SearchEvent>(64);

    let handle = tokio::spawn(async move { execute(engines, ctx, query, tx).await });
    while rx.recv().await.is_some() {}

    let outcome = handle.await.unwrap_or_else(|_| SearchOutcome {
        hits: Vec::new(),
        stats: Vec::new(),
        elapsed_ms: 0,
        cached: false,
        ads_blocked: 0,
    });
    if !config.privacy.no_cache_mode {
        if let Ok(json) = serde_json::to_string(&outcome) {
            state.cache.insert(key, json);
        }
    }

    Html(render_results(&state, &config, &raw, page, &outcome))
}

async fn search_sse(
    State(state): State<AppState>,
    QueryParams(params): QueryParams<SearchParams>,
) -> Sse<impl Stream<Item = Result<Event, Infallible>>> {
    let (config, engines_all) = state.snapshot().await;
    let (tx, mut rx) = mpsc::channel::<SearchEvent>(64);
    let mut tx_slot = Some(tx);

    let query = build_query(&config, &engines_all, &params);
    let mut cached: Option<String> = None;
    let mut key = String::new();

    if let Some(q) = &query {
        key = cache_key(&state, q);
        if !config.privacy.no_cache_mode {
            cached = state.cache.get(&key);
        }
        if cached.is_none() {
            if let Some(tx) = tx_slot.take() {
                let engines = select_engines(&engines_all, q);
                let ctx = make_ctx(&state, &config);
                let q = q.clone();
                tokio::spawn(async move {
                    execute(engines, ctx, q, tx).await;
                });
            }
        }
    }
    // If we did not spawn, close the channel so the stream terminates.
    drop(tx_slot);

    let st = state.clone();
    let stream = stream! {
        match query {
            None => {
                yield Ok::<_, Infallible>(Event::default().event("done").data("{}"));
            }
            Some(q) => {
                if let Some(json) = cached {
                    if let Ok(mut outcome) = serde_json::from_str::<SearchOutcome>(&json) {
                        outcome.cached = true;
                        let start = SearchEvent::Start {
                            query: q.raw.clone(),
                            engines: q.engine_ids.clone(),
                            cached: true,
                        };
                        yield sse_item(&start);
                        let fin = SearchEvent::Final { outcome };
                        yield sse_item(&fin);
                        yield Ok(Event::default().event("done").data("{}"));
                        return;
                    }
                }

                while let Some(mut event) = rx.recv().await {
                    if !config.privacy.strip_trackers {
                        if let SearchEvent::Final { outcome } = &mut event {
                            for hit in &mut outcome.hits {
                                hit.display_url = hit.url.clone();
                            }
                        }
                    }
                    if let SearchEvent::Final { outcome } = &event {
                        if !config.privacy.no_cache_mode {
                            if let Ok(json) = serde_json::to_string(outcome) {
                                st.cache.insert(key.clone(), json);
                            }
                        }
                    }
                    yield sse_item(&event);
                }
                yield Ok(Event::default().event("done").data("{}"));
            }
        }
    };

    Sse::new(stream).keep_alive(KeepAlive::default())
}

fn sse_item(event: &SearchEvent) -> Result<Event, Infallible> {
    let name = match event {
        SearchEvent::Start { .. } => "start",
        SearchEvent::Partial { .. } => "partial",
        SearchEvent::EngineError { .. } => "engine_error",
        SearchEvent::Final { .. } => "final",
    };
    let data = serde_json::to_string(event).unwrap_or_else(|_| "{}".to_string());
    Ok(Event::default().event(name).data(data))
}

async fn health(State(state): State<AppState>) -> Json<serde_json::Value> {
    let (config, engines) = state.snapshot().await;
    let open = state.breakers.open_engines();
    let open_circuits: Vec<serde_json::Value> = open
        .iter()
        .map(|(engine, cooldown_secs)| {
            serde_json::json!({
                "engine": engine,
                "cooldown_secs": cooldown_secs,
            })
        })
        .collect();

    let adblock_stats = state.adblock.stats();
    Json(serde_json::json!({
        "status": "ok",
        "engines": engines.iter().map(|e| e.id().to_string()).collect::<Vec<_>>(),
        "cache_bytes": state.cache.used_bytes(),
        "cache_entries": state.cache.len(),
        "breakers_open": open.len(),
        "open_circuits": open_circuits,
        "egress": format!("{:?}", config.egress.mode).to_lowercase(),
        "adblock": {
            "enabled": adblock_stats.enabled,
            "rules": adblock_stats.total_rules,
            "blocked_total": adblock_stats.blocked_total,
        },
    }))
}

async fn opensearch(
    State(state): State<AppState>,
    headers: axum::http::HeaderMap,
) -> impl IntoResponse {
    let raw_host = headers
        .get(header::HOST)
        .and_then(|v| v.to_str().ok())
        .filter(|h| !h.is_empty())
        .unwrap_or(state.config.server.bind.as_str());
    let host: String = raw_host
        .chars()
        .filter(|c| c.is_ascii_alphanumeric() || matches!(c, '.' | ':' | '-' | '[' | ']'))
        .collect();
    let host = if host.is_empty() {
        state.config.server.bind.as_str()
    } else {
        host.as_str()
    };
    let scheme = headers
        .get("x-forwarded-proto")
        .and_then(|v| v.to_str().ok())
        .filter(|p| p.eq_ignore_ascii_case("https"))
        .map(|_| "https")
        .unwrap_or("http");
    let origin = format!("{scheme}://{host}");
    let body = format!(
        concat!(
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n",
            "<OpenSearchDescription xmlns=\"http://a9.com/-/spec/opensearch/1.1/\">\n",
            "  <ShortName>Lethe</ShortName>\n",
            "  <Description>Private self-hosted metasearch</Description>\n",
            "  <InputEncoding>UTF-8</InputEncoding>\n",
            "  <Url type=\"text/html\" method=\"get\" template=\"{origin}/search?q={{searchTerms}}\"/>\n",
            "</OpenSearchDescription>\n"
        ),
        origin = origin
    );
    (
        [(
            header::CONTENT_TYPE,
            HeaderValue::from_static("application/opensearchdescription+xml; charset=utf-8"),
        )],
        body,
    )
}

async fn stylesheet() -> impl IntoResponse {
    (
        [(
            header::CONTENT_TYPE,
            HeaderValue::from_static("text/css; charset=utf-8"),
        )],
        include_str!("../assets/app.css"),
    )
}

async fn script() -> impl IntoResponse {
    (
        [(
            header::CONTENT_TYPE,
            HeaderValue::from_static("text/javascript; charset=utf-8"),
        )],
        include_str!("../assets/app.js"),
    )
}

fn render_badges(state: &AppState, config: &Config) -> Markup {
    let (egress_class, egress_label) = match config.egress.mode {
        EgressMode::Direct => ("badge badge-warn", "egress: direct (IP visible)"),
        EgressMode::Tor => ("badge badge-ok", "egress: tor"),
        EgressMode::Proxy => ("badge", "egress: proxy"),
    };
    let cache_off = config.privacy.no_cache_mode || config.cache.max_bytes == 0;
    let open = state.breakers.open_engines();

    html! {
        div class="badges" {
            span class=(egress_class) { (egress_label) }
            @if cache_off {
                span class="badge badge-ok" { "cache: off" }
            } @else {
                span class="badge" { "cache: memory" }
            }
            @if config.adblock.enabled && state.adblock.is_enabled() {
                span class="badge badge-ok" { "adblock: on" }
            } @else {
                span class="badge" { "adblock: off" }
            }
            @for (engine, secs) in open {
                span class="badge badge-warn" { "circuit open: " (engine) " (" (secs) "s)" }
            }
        }
    }
}

fn render_index(state: &AppState, config: &Config, notice: Option<&str>) -> String {
    let theme = &config.ui.theme;
    html! {
        (DOCTYPE)
        html lang="en" data-theme=(theme) {
            head {
                meta charset="utf-8";
                meta name="viewport" content="width=device-width, initial-scale=1";
                meta name="referrer" content="no-referrer";
                title { "Lethe — private metasearch" }
                link rel="stylesheet" href="/static/app.css";
                link rel="search" type="application/opensearchdescription+xml" title="Lethe" href="/opensearch.xml";
            }
            body {
                header class="site" {
                    h1 { "Lethe" }
                    p class="tagline" { "Private metasearch. No logs, no cookies, no third-party assets." }
                    (render_badges(state, config))
                }
                main {
                    form id="search-form" action="/search" method="get" {
                        input type="search" name="q" id="q" placeholder="Search the web privately…" autocomplete="off" autofocus required;
                        button type="submit" { "Search" }
                    }
                    @if let Some(message) = notice {
                        p class="notice" { (message) }
                    }
                    p id="status" class="status" {}
                    div id="results" {}
                    nav id="pagination" class="pagination" aria-label="Pagination" {}
                }
                footer {
                    p { "Runs locally · " a href="https://github.com/GitGuru29/Titan-browser" rel="noreferrer noopener" target="_blank" { "source" } }
                }
                script src="/static/app.js" {}
            }
        }
    }
    .into_string()
}

fn page_href(query: &str, page: u32) -> String {
    let mut ser = url::form_urlencoded::Serializer::new(String::new());
    ser.append_pair("q", query);
    ser.append_pair("page", &page.to_string());
    format!("/search?{}", ser.finish())
}

fn render_pagination(query: &str, page: u32, has_hits: bool) -> Markup {
    html! {
        nav id="pagination" class="pagination" aria-label="Pagination" {
            @if page > 1 {
                a class="page-link" href=(page_href(query, page - 1)) { "Previous" }
            }
            span class="page-current" { "Page " (page) }
            @if has_hits {
                a class="page-link" href=(page_href(query, page + 1)) { "Next" }
            }
        }
    }
}

fn render_results(
    state: &AppState,
    config: &Config,
    query: &str,
    page: u32,
    outcome: &SearchOutcome,
) -> String {
    html! {
        (DOCTYPE)
        html lang="en" data-theme=(config.ui.theme) {
            head {
                meta charset="utf-8";
                meta name="viewport" content="width=device-width, initial-scale=1";
                meta name="referrer" content="no-referrer";
                title { "Lethe — " (query) }
                link rel="stylesheet" href="/static/app.css";
                link rel="search" type="application/opensearchdescription+xml" title="Lethe" href="/opensearch.xml";
            }
            body {
                header class="site" {
                    h1 { a href="/" { "Lethe" } }
                    p class="tagline" { "Private metasearch" }
                    (render_badges(state, config))
                }
                main {
                    form id="search-form" action="/search" method="get" {
                        input type="search" name="q" id="q" value=(query) autocomplete="off" autofocus required;
                        button type="submit" { "Search" }
                    }
                    p id="status" class="status" {
                        (outcome.hits.len()) " results in " (outcome.elapsed_ms) " ms"
                        @if outcome.cached { " (cached)" }
                        @if outcome.ads_blocked > 0 { " · " (outcome.ads_blocked) " ads blocked" }
                    }
                    div id="results" {
                        (render_hit_list(config, &outcome.hits))
                    }
                    (render_pagination(query, page, !outcome.hits.is_empty()))
                    (render_stats(config, &outcome.stats))
                }
                footer {
                    p { "Runs locally · " a href="https://github.com/GitGuru29/Titan-browser" rel="noreferrer noopener" target="_blank" { "source" } }
                }
                script src="/static/app.js" {}
            }
        }
    }
    .into_string()
}

fn render_hit_list(config: &Config, hits: &[FusedHit]) -> Markup {
    html! {
        ol class="results-list" {
            @for hit in hits {
                @let shown_url = if config.privacy.strip_trackers {
                    &hit.display_url
                } else {
                    &hit.url
                };
                li class="result" {
                    a class="title" href=(lethe_privacy::safe_href(shown_url)) rel="noreferrer noopener" target="_blank" { (hit.title) }
                    cite { (shown_url) }
                    p class="snippet" { (hit.snippet) }
                    @if !hit.sources.is_empty() {
                        div class="sources" {
                            @for (i, source) in hit.sources.iter().enumerate() {
                                @if i > 0 { span { " · " } }
                                span { (source.engine) " #" (source.rank) }
                            }
                        }
                    }
                }
            }
        }
    }
}

fn render_stats(config: &Config, stats: &[EngineStat]) -> Markup {
    if !config.ui.show_engine_timings || stats.is_empty() {
        return html! {};
    }
    html! {
        details class="stats" {
            summary { "Engines" }
            ul {
                @for stat in stats {
                    li {
                        (stat.engine) " — "
                        @if stat.ok {
                            (stat.hits) " hits, " (stat.elapsed_ms) " ms"
                        } @else {
                            "unavailable"
                            @if let Some(error) = &stat.error {
                                ": " (error)
                            }
                        }
                    }
                }
            }
        }
    }
}
