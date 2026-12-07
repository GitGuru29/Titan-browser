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

#[derive(Clone)]
pub struct AppState {
    pub config: Arc<Config>,
    pub engines: Arc<Vec<Arc<dyn Engine>>>,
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
            engines,
            http,
            cache,
            breakers,
            limit,
            rate,
            adblock,
        }
    }
}

pub fn router(state: AppState) -> Router {
    Router::new()
        .route("/", get(index))
        .route("/search", get(search_ssr))
        .route("/api/search/stream", get(search_sse))
        .route("/proxy/media", get(media::proxy_media))
        .route("/healthz", get(health))
        .route("/static/app.css", get(stylesheet))
        .route("/static/app.js", get(script))
        .layer(middleware::from_fn(security_headers))
        .with_state(state)
}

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

fn build_query(state: &AppState, params: &SearchParams) -> Option<CoreQuery> {
    let raw = params.q.as_deref().unwrap_or("").trim();
    if raw.is_empty() {
        return None;
    }
    let raw: String = raw
        .chars()
        .take(state.config.search.max_query_len)
        .collect();

    let available: Vec<String> = state.engines.iter().map(|e| e.id().to_string()).collect();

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
    ids.truncate(state.config.search.max_engines);

    let safe = match state.config.search.safe_search {
        ConfigSafeSearch::Off => SafeSearch::Off,
        ConfigSafeSearch::Moderate => SafeSearch::Moderate,
        ConfigSafeSearch::Strict => SafeSearch::Strict,
    };

    let page = params.page.unwrap_or(1).max(1);
    Some(CoreQuery::new(raw, ids, page, safe))
}

fn select_engines(state: &AppState, query: &CoreQuery) -> Vec<Arc<dyn Engine>> {
    state
        .engines
        .iter()
        .filter(|e| query.engine_ids.iter().any(|id| id == e.id()))
        .cloned()
        .collect()
}

fn make_ctx(state: &AppState) -> SearchCtx {
    SearchCtx {
        deadline: tokio::time::Instant::now()
            + Duration::from_millis(state.config.search.deadline_ms),
        per_engine_timeout: Duration::from_millis(state.config.search.per_engine_timeout_ms),
        max_hits: state.config.search.max_hits_per_engine,
        http: state.http.clone(),
        cancel: CancellationToken::new(),
        limit: state.limit.clone(),
        breakers: state.breakers.clone(),
        rate: state.rate.clone(),
        adblock: if state.config.adblock.enabled && state.config.adblock.filter_search_results {
            state.adblock.clone()
        } else {
            Arc::new(AdblockEngine::disabled())
        },
    }
}

fn cache_key(state: &AppState, query: &CoreQuery) -> String {
    let mut hasher = blake3::Hasher::new();
    hasher.update(b"v1\0");
    hasher.update(query.normalized.as_bytes());
    for id in &query.engine_ids {
        hasher.update(b"\0");
        hasher.update(id.as_bytes());
    }
    hasher.update(&query.page.to_le_bytes());
    let _ = state; // reserved for future per-config namespacing
    hasher.finalize().to_hex().to_string()
}

async fn index(State(state): State<AppState>) -> Html<String> {
    Html(render_index(&state, None))
}

async fn search_ssr(
    State(state): State<AppState>,
    QueryParams(params): QueryParams<SearchParams>,
) -> Html<String> {
    let Some(query) = build_query(&state, &params) else {
        return Html(render_index(&state, Some("Enter a query to search.")));
    };
    let raw = query.raw.clone();
    let page = query.page;
    let key = cache_key(&state, &query);
    if !state.config.privacy.no_cache_mode {
        if let Some(json) = state.cache.get(&key) {
            if let Ok(mut outcome) = serde_json::from_str::<SearchOutcome>(&json) {
                outcome.cached = true;
                return Html(render_results(&state, &raw, page, &outcome));
            }
        }
    }

    let engines = select_engines(&state, &query);
    let ctx = make_ctx(&state);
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
    if !state.config.privacy.no_cache_mode {
        if let Ok(json) = serde_json::to_string(&outcome) {
            state.cache.insert(key, json);
        }
    }

    Html(render_results(&state, &raw, page, &outcome))
}

async fn search_sse(
    State(state): State<AppState>,
    QueryParams(params): QueryParams<SearchParams>,
) -> Sse<impl Stream<Item = Result<Event, Infallible>>> {
    let (tx, mut rx) = mpsc::channel::<SearchEvent>(64);
    let mut tx_slot = Some(tx);

    let query = build_query(&state, &params);
    let mut cached: Option<String> = None;
    let mut key = String::new();

    if let Some(q) = &query {
        key = cache_key(&state, q);
        if !state.config.privacy.no_cache_mode {
            cached = state.cache.get(&key);
        }
        if cached.is_none() {
            if let Some(tx) = tx_slot.take() {
                let engines = select_engines(&state, q);
                let ctx = make_ctx(&state);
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
                    if !st.config.privacy.strip_trackers {
                        if let SearchEvent::Final { outcome } = &mut event {
                            for hit in &mut outcome.hits {
                                hit.display_url = hit.url.clone();
                            }
                        }
                    }
                    if let SearchEvent::Final { outcome } = &event {
                        if !st.config.privacy.no_cache_mode {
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
        "engines": state.engines.iter().map(|e| e.id().to_string()).collect::<Vec<_>>(),
        "cache_bytes": state.cache.used_bytes(),
        "cache_entries": state.cache.len(),
        "breakers_open": open.len(),
        "open_circuits": open_circuits,
        "egress": format!("{:?}", state.config.egress.mode).to_lowercase(),
        "adblock": {
            "enabled": adblock_stats.enabled,
            "rules": adblock_stats.total_rules,
            "blocked_total": adblock_stats.blocked_total,
        },
    }))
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

fn render_badges(state: &AppState) -> Markup {
    let (egress_class, egress_label) = match state.config.egress.mode {
        EgressMode::Direct => ("badge badge-warn", "egress: direct (IP visible)"),
        EgressMode::Tor => ("badge badge-ok", "egress: tor"),
        EgressMode::Proxy => ("badge", "egress: proxy"),
    };
    let cache_off = state.config.privacy.no_cache_mode || state.config.cache.max_bytes == 0;
    let open = state.breakers.open_engines();

    html! {
        div class="badges" {
            span class=(egress_class) { (egress_label) }
            @if cache_off {
                span class="badge badge-ok" { "cache: off" }
            } @else {
                span class="badge" { "cache: memory" }
            }
            @if state.config.adblock.enabled && state.adblock.is_enabled() {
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

fn render_index(state: &AppState, notice: Option<&str>) -> String {
    let theme = &state.config.ui.theme;
    html! {
        (DOCTYPE)
        html lang="en" data-theme=(theme) {
            head {
                meta charset="utf-8";
                meta name="viewport" content="width=device-width, initial-scale=1";
                meta name="referrer" content="no-referrer";
                title { "Lethe — private metasearch" }
                link rel="stylesheet" href="/static/app.css";
            }
            body {
                header class="site" {
                    h1 { "Lethe" }
                    p class="tagline" { "Private metasearch. No logs, no cookies, no third-party assets." }
                    (render_badges(state))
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

fn render_results(state: &AppState, query: &str, page: u32, outcome: &SearchOutcome) -> String {
    let config = &state.config;
    html! {
        (DOCTYPE)
        html lang="en" data-theme=(config.ui.theme) {
            head {
                meta charset="utf-8";
                meta name="viewport" content="width=device-width, initial-scale=1";
                meta name="referrer" content="no-referrer";
                title { "Lethe — " (query) }
                link rel="stylesheet" href="/static/app.css";
            }
            body {
                header class="site" {
                    h1 { a href="/" { "Lethe" } }
                    p class="tagline" { "Private metasearch" }
                    (render_badges(state))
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
