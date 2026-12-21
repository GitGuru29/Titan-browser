//! Golden-fixture regression tests across all upstream engine adapters.
//!
//! Serves recorded HTML/JSON fixtures from `tests/fixtures/` over an in-process
//! axum HTTP server so adapter drift or parsing regressions fail loudly offline.

use std::sync::Arc;
use std::time::Duration;

use axum::response::Html;
use axum::routing::get;
use axum::{Json, Router};
use lethe_core::{
    AdblockEngine, BreakerRegistry, Engine, Query, RateLimiter, SafeSearch, SearchCtx,
};
use lethe_engines::{
    BraveEngine, DuckDuckGoEngine, KagiEngine, MarginaliaEngine, MojeekEngine, SearxngEngine,
    WikipediaEngine,
};
use lethe_http::HttpClient;
use serde_json::Value;
use tokio::sync::Semaphore;
use tokio::time::Instant;
use tokio_util::sync::CancellationToken;

const DDG_HTML: &str = include_str!("../../../tests/fixtures/duckduckgo.html");
const SEARX_JSON: &str = include_str!("../../../tests/fixtures/searxng.json");
const WIKI_JSON: &str = include_str!("../../../tests/fixtures/wikipedia.json");
const MARGINALIA_JSON: &str = include_str!("../../../tests/fixtures/marginalia.json");
const BRAVE_JSON: &str = include_str!("../../../tests/fixtures/brave.json");
const MOJEEK_JSON: &str = include_str!("../../../tests/fixtures/mojeek.json");
const KAGI_JSON: &str = include_str!("../../../tests/fixtures/kagi.json");

async fn spawn_fixture_server() -> String {
    let searx: Value = serde_json::from_str(SEARX_JSON).unwrap();
    let wiki: Value = serde_json::from_str(WIKI_JSON).unwrap();
    let marginalia: Value = serde_json::from_str(MARGINALIA_JSON).unwrap();
    let brave: Value = serde_json::from_str(BRAVE_JSON).unwrap();
    let mojeek: Value = serde_json::from_str(MOJEEK_JSON).unwrap();
    let kagi: Value = serde_json::from_str(KAGI_JSON).unwrap();

    let app = Router::new()
        .route("/ddg/html/", get(|| async { Html(DDG_HTML) }))
        .route("/searx/search", get(move || async move { Json(searx) }))
        .route("/w/api.php", get(move || async move { Json(wiki) }))
        .route(
            "/marginalia/search",
            get(move || async move { Json(marginalia) }),
        )
        .route(
            "/brave/res/v1/web/search",
            get(move || async move { Json(brave) }),
        )
        .route("/mojeek/search", get(move || async move { Json(mojeek) }))
        .route(
            "/kagi/api/v0/search",
            get(move || async move { Json(kagi) }),
        );

    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();
    tokio::spawn(async move {
        axum::serve(listener, app).await.unwrap();
    });
    format!("http://{addr}")
}

fn test_ctx() -> SearchCtx {
    SearchCtx {
        deadline: Instant::now() + Duration::from_secs(5),
        per_engine_timeout: Duration::from_secs(5),
        max_hits: 10,
        http: Arc::new(HttpClient::new(Duration::from_secs(2), 1024 * 1024, None).unwrap()),
        cancel: CancellationToken::new(),
        limit: Arc::new(Semaphore::new(8)),
        breakers: Arc::new(BreakerRegistry::new(3, Duration::from_secs(60))),
        rate: Arc::new(RateLimiter::new(0)),
        adblock: Arc::new(AdblockEngine::disabled()),
    }
}

#[tokio::test]
async fn all_adapters_parse_golden_fixtures() {
    let base = spawn_fixture_server().await;
    let ctx = test_ctx();
    let query = Query::new("rust metasearch", vec![], 1, SafeSearch::Moderate);

    let ddg = DuckDuckGoEngine::with_endpoint(0.8, Some(format!("{base}/ddg/html/")));
    let ddg_hits = ddg.search(&ctx, &query).await.unwrap();
    assert_eq!(ddg_hits.len(), 2);
    assert_eq!(ddg_hits[0].url, "https://doc.rust-lang.org/book/");
    assert_eq!(ddg_hits[0].title, "The Rust Programming Language");
    assert_eq!(ddg_hits[1].url, "https://tokio.rs/");

    let searx = SearxngEngine::new("searx".into(), format!("{base}/searx"), 1.0, vec![]);
    let searx_hits = searx.search(&ctx, &query).await.unwrap();
    assert_eq!(searx_hits.len(), 2);
    assert_eq!(searx_hits[0].url, "https://docs.searxng.org/");

    let wiki = WikipediaEngine::new("wikipedia".into(), Some("en"), Some(base.clone()), 1.0);
    let wiki_hits = wiki.search(&ctx, &query).await.unwrap();
    assert_eq!(wiki_hits.len(), 2);
    assert_eq!(
        wiki_hits[0].url,
        format!("{base}/wiki/Rust_(programming_language)")
    );
    assert_eq!(
        wiki_hits[0].snippet,
        "Rust is a general-purpose programming language emphasizing performance & safety."
    );

    let marginalia = MarginaliaEngine::new(
        "marginalia".into(),
        Some(format!("{base}/marginalia")),
        None,
        1.0,
    );
    let marg_hits = marginalia.search(&ctx, &query).await.unwrap();
    assert_eq!(marg_hits.len(), 2);
    assert_eq!(marg_hits[0].url, "https://indie.example/small-web");

    let brave = BraveEngine::new(
        "brave".into(),
        Some(format!("{base}/brave")),
        "fixture-key".into(),
        1.2,
    );
    let brave_hits = brave.search(&ctx, &query).await.unwrap();
    assert_eq!(brave_hits.len(), 2);
    assert_eq!(brave_hits[0].url, "https://doc.rust-lang.org/cargo/");

    let mojeek = MojeekEngine::new(
        "mojeek".into(),
        Some(format!("{base}/mojeek")),
        "fixture-key".into(),
        1.0,
    );
    let mojeek_hits = mojeek.search(&ctx, &query).await.unwrap();
    assert_eq!(mojeek_hits.len(), 2);
    assert_eq!(mojeek_hits[0].url, "https://www.mojeek.com/");

    let kagi = KagiEngine::new(
        "kagi".into(),
        Some(format!("{base}/kagi")),
        "fixture-key".into(),
        1.3,
    );
    let kagi_hits = kagi.search(&ctx, &query).await.unwrap();
    assert_eq!(kagi_hits.len(), 2);
    assert_eq!(kagi_hits[0].url, "https://kagi.example/privacy");
    assert_eq!(kagi_hits[1].url, "https://axum.example/sse");
}
