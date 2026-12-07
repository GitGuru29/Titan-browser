//! End-to-end HTTP adapter tests using an in-process axum mock server.

use std::collections::HashMap;
use std::sync::Arc;
use std::time::Duration;

use axum::extract::Query as AxumQuery;
use axum::http::{HeaderMap, StatusCode};
use axum::routing::get;
use axum::{Json, Router};
use lethe_core::{
    AdblockEngine, BreakerRegistry, Engine, EngineError, Query, RateLimiter, SafeSearch, SearchCtx,
};
use lethe_engines::{
    BraveEngine, KagiEngine, MarginaliaEngine, MojeekEngine, SearxngEngine, WikipediaEngine,
};
use lethe_http::HttpClient;
use serde_json::{json, Value};
use tokio::sync::Semaphore;
use tokio::time::Instant;
use tokio_util::sync::CancellationToken;

async fn spawn_mock_server() -> String {
    let app = Router::new()
        .route(
            "/w/api.php",
            get(|AxumQuery(params): AxumQuery<HashMap<String, String>>| async move {
                assert_eq!(params.get("action").map(String::as_str), Some("query"));
                assert_eq!(params.get("list").map(String::as_str), Some("search"));
                assert_eq!(params.get("srsearch").map(String::as_str), Some("rust async"));
                Json(json!({
                    "query": {
                        "search": [
                            {
                                "title": "Rust (programming language)",
                                "snippet": "<span class=\"searchmatch\">Rust</span> async &amp; concurrency"
                            }
                        ]
                    }
                }))
            }),
        )
        .route(
            "/marginalia/search",
            get(|headers: HeaderMap, AxumQuery(params): AxumQuery<HashMap<String, String>>| async move {
                assert_eq!(
                    headers.get("API-Key").and_then(|v| v.to_str().ok()),
                    Some("test-marg-key")
                );
                assert_eq!(params.get("query").map(String::as_str), Some("rust async"));
                assert_eq!(params.get("nsfw").map(String::as_str), Some("1"));
                Json(json!({
                    "results": [
                        {
                            "url": "https://smallweb.example/rust",
                            "title": "Small Web Rust",
                            "description": "Independent article"
                        }
                    ]
                }))
            }),
        )
        .route(
            "/brave/res/v1/web/search",
            get(|headers: HeaderMap, AxumQuery(params): AxumQuery<HashMap<String, String>>| async move {
                assert_eq!(
                    headers
                        .get("X-Subscription-Token")
                        .and_then(|v| v.to_str().ok()),
                    Some("test-brave-key")
                );
                assert_eq!(params.get("q").map(String::as_str), Some("rust async"));
                assert_eq!(params.get("safesearch").map(String::as_str), Some("strict"));
                Json(json!({
                    "query": {"original": "rust async"},
                    "web": {
                        "results": [
                            {
                                "url": "https://brave.example/rust",
                                "title": "Brave Rust Hit",
                                "description": "Fast & private"
                            }
                        ]
                    }
                }))
            }),
        )
        .route(
            "/mojeek/search",
            get(|AxumQuery(params): AxumQuery<HashMap<String, String>>| async move {
                assert_eq!(params.get("api_key").map(String::as_str), Some("test-mojeek-key"));
                assert_eq!(params.get("fmt").map(String::as_str), Some("json"));
                Json(json!({
                    "response": {
                        "status": "OK",
                        "results": [
                            {
                                "url": "https://mojeek.example/rust",
                                "title": "Mojeek Rust Hit",
                                "desc": "Independent index"
                            }
                        ]
                    }
                }))
            }),
        )
        .route(
            "/searx/search",
            get(|AxumQuery(params): AxumQuery<HashMap<String, String>>| async move {
                assert_eq!(params.get("format").map(String::as_str), Some("json"));
                assert_eq!(params.get("categories").map(String::as_str), Some("it"));
                Json(json!({
                    "results": [
                        {
                            "url": "https://searx.example/rust",
                            "title": "SearX Rust Hit",
                            "content": "Federated"
                        }
                    ]
                }))
            }),
        )
        .route(
            "/kagi/api/v0/search",
            get(|headers: HeaderMap, AxumQuery(params): AxumQuery<HashMap<String, String>>| async move {
                assert_eq!(
                    headers.get("Authorization").and_then(|v| v.to_str().ok()),
                    Some("Bot test-kagi-key")
                );
                assert_eq!(params.get("q").map(String::as_str), Some("rust async"));
                Json(json!({
                    "data": [
                        {
                            "t": 0,
                            "url": "https://kagi.example/rust",
                            "title": "Kagi Rust Hit",
                            "snippet": "Clean result"
                        },
                        {
                            "t": 1,
                            "list": ["rust tokio"]
                        }
                    ]
                }))
            }),
        )
        .route(
            "/blocked/res/v1/web/search",
            get(|| async { (StatusCode::TOO_MANY_REQUESTS, Json(Value::Null)) }),
        );

    let listener = tokio::net::TcpListener::bind("127.0.0.1:0")
        .await
        .expect("bind test listener");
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
async fn adapters_send_expected_requests_and_parse_hits() {
    let base = spawn_mock_server().await;
    let ctx = test_ctx();
    let q = Query::new("rust async", vec![], 1, SafeSearch::Strict);

    let wiki = WikipediaEngine::new("wikipedia".into(), Some("en"), Some(base.clone()), 1.0);
    let wiki_hits = wiki.search(&ctx, &q).await.unwrap();
    assert_eq!(wiki_hits.len(), 1);
    assert_eq!(
        wiki_hits[0].url,
        format!("{base}/wiki/Rust_(programming_language)")
    );
    assert_eq!(wiki_hits[0].snippet, "Rust async & concurrency");

    let marginalia = MarginaliaEngine::new(
        "marginalia".into(),
        Some(format!("{base}/marginalia")),
        Some("test-marg-key".into()),
        1.0,
    );
    let marg_hits = marginalia.search(&ctx, &q).await.unwrap();
    assert_eq!(marg_hits[0].url, "https://smallweb.example/rust");

    let brave = BraveEngine::new(
        "brave".into(),
        Some(format!("{base}/brave")),
        "test-brave-key".into(),
        1.2,
    );
    let brave_hits = brave.search(&ctx, &q).await.unwrap();
    assert_eq!(brave_hits[0].url, "https://brave.example/rust");

    let mojeek = MojeekEngine::new(
        "mojeek".into(),
        Some(format!("{base}/mojeek")),
        "test-mojeek-key".into(),
        1.0,
    );
    let mojeek_hits = mojeek.search(&ctx, &q).await.unwrap();
    assert_eq!(mojeek_hits[0].url, "https://mojeek.example/rust");

    let searx = SearxngEngine::new(
        "searxng".into(),
        format!("{base}/searx"),
        1.0,
        vec!["it".into()],
    );
    let searx_hits = searx.search(&ctx, &q).await.unwrap();
    assert_eq!(searx_hits[0].url, "https://searx.example/rust");

    let kagi = KagiEngine::new(
        "kagi".into(),
        Some(format!("{base}/kagi")),
        "test-kagi-key".into(),
        1.3,
    );
    let kagi_hits = kagi.search(&ctx, &q).await.unwrap();
    assert_eq!(kagi_hits.len(), 1);
    assert_eq!(kagi_hits[0].url, "https://kagi.example/rust");

    let blocked = BraveEngine::new(
        "brave".into(),
        Some(format!("{base}/blocked")),
        "test-brave-key".into(),
        1.0,
    );
    let err = blocked.search(&ctx, &q).await.unwrap_err();
    assert!(matches!(err, EngineError::Blocked));
}
