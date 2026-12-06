//! HTTP-level integration tests: route wiring, security headers and SSR output.
//!
//! Uses the offline mock engine, so no network is required.

use std::sync::Arc;
use std::time::Duration;

use axum::body::Body;
use axum::http::{Request, StatusCode};
use http_body_util::BodyExt;
use lethe_cache::Cache;
use lethe_config::Config;
use lethe_core::{BreakerRegistry, Engine, RateLimiter};
use lethe_engines::MockEngine;
use lethe_http::HttpClient;
use lethe_web::{router, AppState};
use tokio::sync::Semaphore;
use tower::ServiceExt;

fn app() -> axum::Router {
    let config = Arc::new(Config::default());
    let http = Arc::new(HttpClient::new(Duration::from_secs(2), 1 << 20, None).unwrap());
    let engines: Vec<Arc<dyn Engine>> = vec![Arc::new(MockEngine::new("mock".to_string(), 1.0))];

    let state = AppState::new(
        config,
        Arc::new(engines),
        http,
        Arc::new(Cache::new(1 << 20, Duration::from_secs(60))),
        Arc::new(BreakerRegistry::new(3, Duration::from_secs(60))),
        Arc::new(Semaphore::new(8)),
        Arc::new(RateLimiter::new(0)),
    );
    router(state)
}

async fn body_text(response: axum::response::Response) -> String {
    let bytes = response.into_body().collect().await.unwrap().to_bytes();
    String::from_utf8(bytes.to_vec()).unwrap()
}

#[tokio::test]
async fn health_reports_ok_and_engines() {
    let response = app()
        .oneshot(
            Request::builder()
                .uri("/healthz")
                .body(Body::empty())
                .unwrap(),
        )
        .await
        .unwrap();
    assert_eq!(response.status(), StatusCode::OK);
    let text = body_text(response).await;
    assert!(text.contains("\"status\":\"ok\""));
    assert!(text.contains("\"mock\""));
}

#[tokio::test]
async fn index_sets_privacy_headers() {
    let response = app()
        .oneshot(Request::builder().uri("/").body(Body::empty()).unwrap())
        .await
        .unwrap();
    assert_eq!(response.status(), StatusCode::OK);

    let headers = response.headers();
    assert_eq!(headers.get("referrer-policy").unwrap(), "no-referrer");
    assert!(headers.get("content-security-policy").is_some());
    assert_eq!(headers.get("x-content-type-options").unwrap(), "nosniff");

    let text = body_text(response).await;
    assert!(text.contains("Private metasearch"));
}

#[tokio::test]
async fn ssr_search_returns_fused_host_capped_results() {
    let response = app()
        .oneshot(
            Request::builder()
                .uri("/search?q=privacy")
                .body(Body::empty())
                .unwrap(),
        )
        .await
        .unwrap();
    assert_eq!(response.status(), StatusCode::OK);

    let text = body_text(response).await;
    // Mock engine returns 5 hits on one host; fusion caps to 3.
    assert_eq!(text.matches("<li class=\"result\">").count(), 3);
    // The query is echoed into the search box for refinement.
    assert!(text.contains("value=\"privacy\""));
}

#[tokio::test]
async fn empty_query_renders_notice() {
    let response = app()
        .oneshot(
            Request::builder()
                .uri("/search")
                .body(Body::empty())
                .unwrap(),
        )
        .await
        .unwrap();
    assert_eq!(response.status(), StatusCode::OK);
    let text = body_text(response).await;
    assert!(text.contains("Enter a query to search."));
}
