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
use lethe_core::{AdblockEngine, BreakerRegistry, Engine, RateLimiter};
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
        Arc::new(AdblockEngine::with_builtin()),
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
    assert!(text.contains("\"adblock\""));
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
async fn reload_from_config_swaps_engine_set() {
    let dir = std::env::temp_dir().join(format!(
        "lethe-reload-{}-{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos()
    ));
    std::fs::create_dir_all(&dir).unwrap();
    let path = dir.join("lethe.toml");

    std::fs::write(
        &path,
        r#"
[engines.alpha]
enabled = true
kind = "mock"
weight = 1.0

[engines.beta]
enabled = false
kind = "mock"
weight = 1.0
"#,
    )
    .unwrap();

    let config = lethe_config::load(path.to_str().unwrap()).unwrap();
    let engines = lethe_engines::build_engines(&config);
    let state = AppState::new(
        Arc::new(config),
        Arc::new(engines),
        Arc::new(HttpClient::new(Duration::from_secs(2), 1 << 20, None).unwrap()),
        Arc::new(Cache::new(1 << 20, Duration::from_secs(60))),
        Arc::new(BreakerRegistry::new(3, Duration::from_secs(60))),
        Arc::new(Semaphore::new(8)),
        Arc::new(RateLimiter::new(0)),
        Arc::new(AdblockEngine::with_builtin()),
    );

    let (_, eng) = state.snapshot().await;
    let ids: Vec<String> = eng.iter().map(|e| e.id().to_string()).collect();
    assert_eq!(ids, vec!["alpha"]);

    // Flip enable/disable and change weight (weight is baked into engine at build time).
    std::fs::write(
        &path,
        r#"
[engines.alpha]
enabled = false
kind = "mock"
weight = 1.0

[engines.beta]
enabled = true
kind = "mock"
weight = 2.5
"#,
    )
    .unwrap();

    let summary = state
        .reload_from_path(path.to_str().unwrap())
        .await
        .unwrap();
    assert_eq!(summary.engine_ids, vec!["beta"]);
    let (_, eng2) = state.snapshot().await;
    let ids2: Vec<String> = eng2.iter().map(|e| e.id().to_string()).collect();
    assert_eq!(ids2, vec!["beta"]);
    assert_eq!(eng2[0].weight(), 2.5);

    // Invalid config keeps previous engine set.
    std::fs::write(&path, "not = [valid").unwrap();
    let err = state
        .reload_from_path(path.to_str().unwrap())
        .await
        .unwrap_err();
    assert!(!err.is_empty());
    let (_, eng3) = state.snapshot().await;
    let ids3: Vec<String> = eng3.iter().map(|e| e.id().to_string()).collect();
    assert_eq!(ids3, vec!["beta"]);

    let _ = std::fs::remove_dir_all(&dir);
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

#[tokio::test]
async fn ssr_pagination_renders_previous_and_next_links() {
    let page1 = app()
        .oneshot(
            Request::builder()
                .uri("/search?q=rust+lang")
                .body(Body::empty())
                .unwrap(),
        )
        .await
        .unwrap();
    assert_eq!(page1.status(), StatusCode::OK);
    let html1 = body_text(page1).await;
    assert!(html1.contains("Page 1"));
    assert!(!html1.contains(">Previous<"));
    assert!(html1.contains("/search?q=rust+lang&amp;page=2"));

    let page2 = app()
        .oneshot(
            Request::builder()
                .uri("/search?q=rust+lang&page=2")
                .body(Body::empty())
                .unwrap(),
        )
        .await
        .unwrap();
    assert_eq!(page2.status(), StatusCode::OK);
    let html2 = body_text(page2).await;
    assert!(html2.contains("Page 2"));
    assert!(html2.contains("/search?q=rust+lang&amp;page=1"));
    assert!(html2.contains(">Previous<"));
}

#[tokio::test]
async fn media_proxy_is_disabled_by_default_and_blocks_ssrf_when_enabled() {
    let disabled = app()
        .oneshot(
            Request::builder()
                .uri("/proxy/media?url=https://example.com/a.png")
                .body(Body::empty())
                .unwrap(),
        )
        .await
        .unwrap();
    assert_eq!(disabled.status(), StatusCode::FORBIDDEN);

    let mut cfg = Config::default();
    cfg.ui.load_remote_media = true;
    let http = Arc::new(HttpClient::new(Duration::from_secs(2), 1 << 20, None).unwrap());
    let engines: Vec<Arc<dyn Engine>> = vec![Arc::new(MockEngine::new("mock".to_string(), 1.0))];
    let enabled_app = router(AppState::new(
        Arc::new(cfg),
        Arc::new(engines),
        http,
        Arc::new(Cache::new(1 << 20, Duration::from_secs(60))),
        Arc::new(BreakerRegistry::new(3, Duration::from_secs(60))),
        Arc::new(Semaphore::new(8)),
        Arc::new(RateLimiter::new(0)),
        Arc::new(AdblockEngine::with_builtin()),
    ));

    for target in [
        "http://127.0.0.1:8080/a.png",
        "http://169.254.169.254/latest/meta-data/",
        "http://localhost/secret.png",
        "http://[::1]/a.png",
        "https://ad.doubleclick.net/pixel.png",
    ] {
        let resp = enabled_app
            .clone()
            .oneshot(
                Request::builder()
                    .uri(format!("/proxy/media?url={target}"))
                    .body(Body::empty())
                    .unwrap(),
            )
            .await
            .unwrap();
        assert_eq!(
            resp.status(),
            StatusCode::FORBIDDEN,
            "expected SSRF block for {target}"
        );
    }
}

#[tokio::test]
async fn opensearch_descriptor_exposes_search_template_and_head_link() {
    let index = app()
        .oneshot(Request::builder().uri("/").body(Body::empty()).unwrap())
        .await
        .unwrap();
    assert_eq!(index.status(), StatusCode::OK);
    let html = body_text(index).await;
    assert!(html.contains("application/opensearchdescription+xml"));
    assert!(html.contains("href=\"/opensearch.xml\""));

    let xml_resp = app()
        .oneshot(
            Request::builder()
                .uri("/opensearch.xml")
                .header("host", "search.local:8080")
                .body(Body::empty())
                .unwrap(),
        )
        .await
        .unwrap();
    assert_eq!(xml_resp.status(), StatusCode::OK);
    assert_eq!(
        xml_resp.headers().get("content-type").unwrap(),
        "application/opensearchdescription+xml; charset=utf-8"
    );
    let xml = body_text(xml_resp).await;
    assert!(xml.contains("<ShortName>Lethe</ShortName>"));
    assert!(xml.contains("template=\"http://search.local:8080/search?q={searchTerms}\""));
}
