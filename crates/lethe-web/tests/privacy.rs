//! Privacy regression tests (M3):
//! - strict security headers & outbound link attributes
//! - `no_cache_mode` honored across SSR and SSE endpoints
//! - SSR cache hit/miss parity with SSE
//! - egress and open-circuit status visibility in UI and `/healthz`
//! - no cookies / referer headers sent upstream and no query text logged at warn level

use std::io::Write;
use std::sync::{Arc, Mutex};
use std::time::Duration;

use axum::body::Body;
use axum::http::{HeaderMap, Request, StatusCode};
use axum::routing::get;
use axum::{Json, Router};
use http_body_util::BodyExt;
use lethe_cache::Cache;
use lethe_config::{Config, EgressMode};
use lethe_core::{AdblockEngine, BreakerRegistry, Engine, RateLimiter};
use lethe_engines::{MockEngine, SearxngEngine};
use lethe_http::HttpClient;
use lethe_web::{router, AppState};
use serde_json::{json, Value};
use tokio::sync::Semaphore;
use tower::ServiceExt;
use tracing_subscriber::fmt::MakeWriter;
use tracing_subscriber::EnvFilter;

fn build_state(config: Config, engines: Vec<Arc<dyn Engine>>) -> AppState {
    let cache_bytes = if config.privacy.no_cache_mode {
        0
    } else {
        config.cache.max_bytes
    };
    AppState::new(
        Arc::new(config),
        Arc::new(engines),
        Arc::new(HttpClient::new(Duration::from_secs(2), 1 << 20, None).unwrap()),
        Arc::new(Cache::new(cache_bytes, Duration::from_secs(60))),
        Arc::new(BreakerRegistry::new(2, Duration::from_secs(60))),
        Arc::new(Semaphore::new(8)),
        Arc::new(RateLimiter::new(0)),
        Arc::new(AdblockEngine::with_builtin()),
    )
}

async fn body_text(response: axum::response::Response) -> String {
    let bytes = response.into_body().collect().await.unwrap().to_bytes();
    String::from_utf8(bytes.to_vec()).unwrap()
}

#[derive(Clone, Default)]
struct BufWriter(Arc<Mutex<Vec<u8>>>);

impl Write for BufWriter {
    fn write(&mut self, buf: &[u8]) -> std::io::Result<usize> {
        self.0.lock().unwrap().extend_from_slice(buf);
        Ok(buf.len())
    }

    fn flush(&mut self) -> std::io::Result<()> {
        Ok(())
    }
}

impl<'a> MakeWriter<'a> for BufWriter {
    type Writer = Self;
    fn make_writer(&'a self) -> Self::Writer {
        self.clone()
    }
}

#[tokio::test]
async fn security_headers_badges_and_outbound_rel_are_present() {
    let state = build_state(
        Config::default(),
        vec![Arc::new(MockEngine::new("mock".into(), 1.0))],
    );
    state.breakers.record("mock", false);
    state.breakers.record("mock", false);
    let app = router(state);

    let index = app
        .clone()
        .oneshot(Request::builder().uri("/").body(Body::empty()).unwrap())
        .await
        .unwrap();
    let h = index.headers();
    assert_eq!(h.get("referrer-policy").unwrap(), "no-referrer");
    assert_eq!(h.get("x-content-type-options").unwrap(), "nosniff");
    assert_eq!(h.get("permissions-policy").unwrap(), "interest-cohort=()");
    assert_eq!(h.get("cross-origin-opener-policy").unwrap(), "same-origin");
    let csp = h.get("content-security-policy").unwrap().to_str().unwrap();
    assert!(csp.contains("default-src 'self'"));
    assert!(!csp.contains("unsafe-inline"));

    let html = body_text(index).await;
    assert!(html.contains("egress: direct (IP visible)"));
    assert!(html.contains("cache: memory"));
    assert!(html.contains("adblock: on"));
    assert!(html.contains("circuit open: mock ("));

    let health = app
        .oneshot(
            Request::builder()
                .uri("/healthz")
                .body(Body::empty())
                .unwrap(),
        )
        .await
        .unwrap();
    let health_json: Value = serde_json::from_str(&body_text(health).await).unwrap();
    assert_eq!(health_json["breakers_open"], 1);
    assert_eq!(health_json["open_circuits"][0]["engine"], "mock");
}

#[tokio::test]
async fn tor_and_no_cache_badges_render_when_configured() {
    let mut cfg = Config::default();
    cfg.egress.mode = EgressMode::Tor;
    cfg.privacy.no_cache_mode = true;

    let app = router(build_state(
        cfg,
        vec![Arc::new(MockEngine::new("mock".into(), 1.0))],
    ));

    let resp = app
        .clone()
        .oneshot(Request::builder().uri("/").body(Body::empty()).unwrap())
        .await
        .unwrap();
    let html = body_text(resp).await;
    assert!(html.contains("egress: tor"));
    assert!(html.contains("cache: off"));

    let ssr = app
        .clone()
        .oneshot(
            Request::builder()
                .uri("/search?q=no-cache-test")
                .body(Body::empty())
                .unwrap(),
        )
        .await
        .unwrap();
    assert_eq!(ssr.status(), StatusCode::OK);
    let ssr_html = body_text(ssr).await;
    assert!(ssr_html.contains("rel=\"noreferrer noopener\""));
    assert!(!ssr_html.contains("(cached)"));

    let sse = app
        .clone()
        .oneshot(
            Request::builder()
                .uri("/api/search/stream?q=no-cache-test")
                .body(Body::empty())
                .unwrap(),
        )
        .await
        .unwrap();
    assert_eq!(sse.status(), StatusCode::OK);
    let _ = body_text(sse).await;

    let health = app
        .oneshot(
            Request::builder()
                .uri("/healthz")
                .body(Body::empty())
                .unwrap(),
        )
        .await
        .unwrap();
    let health_json: Value = serde_json::from_str(&body_text(health).await).unwrap();
    assert_eq!(health_json["cache_entries"], 0);
    assert_eq!(health_json["cache_bytes"], 0);
}

#[tokio::test]
async fn ssr_populates_and_serves_from_cache() {
    let app = router(build_state(
        Config::default(),
        vec![Arc::new(MockEngine::new("mock".into(), 1.0))],
    ));

    let first = app
        .clone()
        .oneshot(
            Request::builder()
                .uri("/search?q=ssr-cache-hit")
                .body(Body::empty())
                .unwrap(),
        )
        .await
        .unwrap();
    let first_html = body_text(first).await;
    assert!(!first_html.contains("(cached)"));

    let second = app
        .clone()
        .oneshot(
            Request::builder()
                .uri("/search?q=ssr-cache-hit")
                .body(Body::empty())
                .unwrap(),
        )
        .await
        .unwrap();
    let second_html = body_text(second).await;
    assert!(second_html.contains("(cached)"));
}

#[tokio::test]
async fn outbound_requests_omit_cookies_and_referer_and_default_logs_omit_query() {
    let captured_headers: Arc<Mutex<Vec<(String, String)>>> = Arc::new(Mutex::new(Vec::new()));
    let headers_slot = captured_headers.clone();

    let upstream = Router::new().route(
        "/search",
        get(move |headers: HeaderMap| {
            let headers_slot = headers_slot.clone();
            async move {
                let mut guard = headers_slot.lock().unwrap();
                for (k, v) in &headers {
                    guard.push((
                        k.as_str().to_ascii_lowercase(),
                        v.to_str().unwrap_or("").to_string(),
                    ));
                }
                Json(json!({
                    "results": [
                        {
                            "url": "https://example.org/item?utm_source=tracker&keep=1",
                            "title": "Tracked Hit",
                            "content": "Tracker stripping check"
                        }
                    ]
                }))
            }
        }),
    );

    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();
    tokio::spawn(async move {
        axum::serve(listener, upstream).await.unwrap();
    });

    let searx = SearxngEngine::new(
        "searx".into(),
        format!("http://{addr}"),
        1.0,
        Vec::new(),
    );
    let app = router(build_state(Config::default(), vec![Arc::new(searx)]));

    let logs = BufWriter::default();
    let subscriber = tracing_subscriber::fmt()
        .with_env_filter(EnvFilter::new("warn"))
        .with_writer(logs.clone())
        .finish();

    let canary = "lethe-secret-canary-query-991";
    let guard = tracing::subscriber::set_default(subscriber);
    let resp = app
        .oneshot(
            Request::builder()
                .uri(format!("/search?q={canary}"))
                .header("cookie", "session=secret-user-cookie")
                .header("referer", "https://sensitive-origin.example/page")
                .body(Body::empty())
                .unwrap(),
        )
        .await
        .unwrap();
    drop(guard);

    assert_eq!(resp.status(), StatusCode::OK);
    let html = body_text(resp).await;
    assert!(html.contains("https://example.org/item?keep=1"));
    assert!(!html.contains("utm_source"));

    let outbound = captured_headers.lock().unwrap();
    assert!(!outbound.is_empty());
    for (name, val) in outbound.iter() {
        assert_ne!(name, "cookie", "outbound request must not send cookies");
        assert_ne!(name, "referer", "outbound request must not send referer");
        assert_ne!(name, "x-forwarded-for");
        assert!(!val.contains("secret-user-cookie"));
    }

    let log_text = String::from_utf8(logs.0.lock().unwrap().clone()).unwrap();
    assert!(
        !log_text.contains(canary),
        "query text must never appear in default warn logs: {log_text}"
    );
}
