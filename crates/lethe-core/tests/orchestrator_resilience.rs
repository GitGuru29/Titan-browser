//! Fault-injection and resilience tests for query orchestration (M4).

use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::Arc;
use std::time::Duration;

use async_trait::async_trait;
use lethe_core::{
    execute, AdblockEngine, BreakerRegistry, Engine, EngineError, Query, RateLimiter, RawHit,
    SafeSearch, SearchCtx, SearchEvent,
};
use lethe_http::HttpClient;
use tokio::sync::{mpsc, Semaphore};
use tokio::time::Instant;
use tokio_util::sync::CancellationToken;

struct FastEngine {
    id: String,
    delay: Duration,
}

#[async_trait]
impl Engine for FastEngine {
    fn id(&self) -> &str {
        &self.id
    }

    async fn search(&self, _ctx: &SearchCtx, q: &Query) -> Result<Vec<RawHit>, EngineError> {
        tokio::time::sleep(self.delay).await;
        Ok(vec![RawHit {
            url: format!("https://fast.example/{}", q.normalized),
            title: "Fast Hit".into(),
            snippet: "Quick response".into(),
            rank: 1,
            engine: self.id.clone(),
        }])
    }
}

struct DropFlag(Arc<AtomicBool>);

impl Drop for DropFlag {
    fn drop(&mut self) {
        self.0.store(true, Ordering::SeqCst);
    }
}

struct HangingEngine {
    id: String,
    dropped: Arc<AtomicBool>,
}

#[async_trait]
impl Engine for HangingEngine {
    fn id(&self) -> &str {
        &self.id
    }

    async fn search(&self, ctx: &SearchCtx, _q: &Query) -> Result<Vec<RawHit>, EngineError> {
        let _guard = DropFlag(self.dropped.clone());
        tokio::select! {
            _ = tokio::time::sleep(Duration::from_secs(10)) => Ok(Vec::new()),
            _ = ctx.cancel.cancelled() => Err(EngineError::Cancelled),
        }
    }
}

struct FlakyEngine {
    id: String,
    calls: Arc<AtomicUsize>,
    should_fail: Arc<AtomicBool>,
}

#[async_trait]
impl Engine for FlakyEngine {
    fn id(&self) -> &str {
        &self.id
    }

    async fn search(&self, _ctx: &SearchCtx, _q: &Query) -> Result<Vec<RawHit>, EngineError> {
        self.calls.fetch_add(1, Ordering::SeqCst);
        if self.should_fail.load(Ordering::SeqCst) {
            Err(EngineError::Http(503))
        } else {
            Ok(vec![RawHit {
                url: "https://recovered.example/1".into(),
                title: "Recovered".into(),
                snippet: "Back online".into(),
                rank: 1,
                engine: self.id.clone(),
            }])
        }
    }
}

fn make_ctx(
    deadline_ms: u64,
    per_engine_ms: u64,
    breakers: Arc<BreakerRegistry>,
    rate: Arc<RateLimiter>,
) -> SearchCtx {
    SearchCtx {
        deadline: Instant::now() + Duration::from_millis(deadline_ms),
        per_engine_timeout: Duration::from_millis(per_engine_ms),
        max_hits: 10,
        http: Arc::new(HttpClient::new(Duration::from_secs(1), 1024 * 1024, None).unwrap()),
        cancel: CancellationToken::new(),
        limit: Arc::new(Semaphore::new(8)),
        breakers,
        rate,
        adblock: Arc::new(AdblockEngine::with_builtin()),
    }
}

#[tokio::test]
async fn slow_engine_times_out_while_fast_engine_streams_partial_and_final() {
    let dropped = Arc::new(AtomicBool::new(false));
    let engines: Vec<Arc<dyn Engine>> = vec![
        Arc::new(FastEngine {
            id: "fast".into(),
            delay: Duration::from_millis(5),
        }),
        Arc::new(HangingEngine {
            id: "slow".into(),
            dropped,
        }),
    ];

    let breakers = Arc::new(BreakerRegistry::new(3, Duration::from_secs(60)));
    let rate = Arc::new(RateLimiter::new(0));
    let ctx = make_ctx(300, 80, breakers, rate);
    let q = Query::new(
        "resilience",
        vec!["fast".into(), "slow".into()],
        1,
        SafeSearch::Off,
    );
    let (tx, mut rx) = mpsc::channel(32);

    let outcome = execute(engines, ctx, q, tx).await;

    let mut events = Vec::new();
    while let Ok(ev) = rx.try_recv() {
        events.push(ev);
    }

    assert!(events
        .iter()
        .any(|e| matches!(e, SearchEvent::Partial { engine, .. } if engine == "fast")));
    assert!(events
        .iter()
        .any(|e| matches!(e, SearchEvent::EngineError { engine, .. } if engine == "slow")));
    assert!(events
        .iter()
        .any(|e| matches!(e, SearchEvent::Final { .. })));

    assert_eq!(outcome.hits.len(), 1);
    assert_eq!(outcome.hits[0].url, "https://fast.example/resilience");
    let slow_stat = outcome.stats.iter().find(|s| s.engine == "slow").unwrap();
    assert!(!slow_stat.ok);
    assert_eq!(slow_stat.error.as_deref(), Some("timeout"));
}

#[tokio::test]
async fn deadline_cancels_in_flight_engines() {
    let dropped = Arc::new(AtomicBool::new(false));
    let engines: Vec<Arc<dyn Engine>> = vec![Arc::new(HangingEngine {
        id: "hung".into(),
        dropped: dropped.clone(),
    })];

    let breakers = Arc::new(BreakerRegistry::new(3, Duration::from_secs(60)));
    let rate = Arc::new(RateLimiter::new(0));
    let ctx = make_ctx(60, 5000, breakers, rate);
    let cancel = ctx.cancel.clone();
    let q = Query::new("deadline", vec!["hung".into()], 1, SafeSearch::Off);
    let (tx, _rx) = mpsc::channel(16);

    let outcome = execute(engines, ctx, q, tx).await;
    assert!(outcome.hits.is_empty());
    assert!(outcome.elapsed_ms < 500);
    assert!(cancel.is_cancelled());
    assert!(dropped.load(Ordering::SeqCst));
}

#[tokio::test]
async fn circuit_breaker_opens_skips_and_recovers_after_cooldown() {
    let calls = Arc::new(AtomicUsize::new(0));
    let should_fail = Arc::new(AtomicBool::new(true));
    let engines: Vec<Arc<dyn Engine>> = vec![Arc::new(FlakyEngine {
        id: "flaky".into(),
        calls: calls.clone(),
        should_fail: should_fail.clone(),
    })];

    let breakers = Arc::new(BreakerRegistry::new(2, Duration::from_millis(50)));
    let rate = Arc::new(RateLimiter::new(0));
    let q = Query::new("cb", vec!["flaky".into()], 1, SafeSearch::Off);

    // 2 consecutive failures trip the circuit.
    for _ in 0..2 {
        let (tx, _rx) = mpsc::channel(16);
        let ctx = make_ctx(500, 200, breakers.clone(), rate.clone());
        let outcome = execute(engines.clone(), ctx, q.clone(), tx).await;
        assert!(!outcome.stats[0].ok);
    }
    assert_eq!(calls.load(Ordering::SeqCst), 2);
    assert_eq!(breakers.open_count(), 1);

    // Next execution skips calling FlakyEngine while circuit is open.
    let (tx, _rx) = mpsc::channel(16);
    let ctx = make_ctx(500, 200, breakers.clone(), rate.clone());
    let skipped = execute(engines.clone(), ctx, q.clone(), tx).await;
    assert_eq!(calls.load(Ordering::SeqCst), 2);
    assert_eq!(
        skipped.stats[0].error.as_deref(),
        Some("circuit open — temporarily skipped")
    );

    // Wait out cooldown and allow recovery on half-open trial.
    tokio::time::sleep(Duration::from_millis(65)).await;
    should_fail.store(false, Ordering::SeqCst);
    let (tx, _rx) = mpsc::channel(16);
    let ctx = make_ctx(500, 200, breakers.clone(), rate.clone());
    let recovered = execute(engines, ctx, q, tx).await;
    assert_eq!(calls.load(Ordering::SeqCst), 3);
    assert!(recovered.stats[0].ok);
    assert_eq!(recovered.hits.len(), 1);
    assert_eq!(breakers.open_count(), 0);
}

#[tokio::test]
async fn rate_limiter_skips_over_budget_engine() {
    let calls = Arc::new(AtomicUsize::new(0));
    let engines: Vec<Arc<dyn Engine>> = vec![Arc::new(FlakyEngine {
        id: "limited".into(),
        calls: calls.clone(),
        should_fail: Arc::new(AtomicBool::new(false)),
    })];

    let breakers = Arc::new(BreakerRegistry::new(3, Duration::from_secs(60)));
    let rate = Arc::new(RateLimiter::new(1));
    let q = Query::new("rl", vec!["limited".into()], 1, SafeSearch::Off);

    let (tx, _rx) = mpsc::channel(16);
    let first = execute(
        engines.clone(),
        make_ctx(500, 200, breakers.clone(), rate.clone()),
        q.clone(),
        tx,
    )
    .await;
    assert!(first.stats[0].ok);
    assert_eq!(calls.load(Ordering::SeqCst), 1);

    let (tx, _rx) = mpsc::channel(16);
    let second = execute(engines, make_ctx(500, 200, breakers, rate), q, tx).await;
    assert_eq!(calls.load(Ordering::SeqCst), 1);
    assert_eq!(
        second.stats[0].error.as_deref(),
        Some("rate limited — skipped")
    );
}

struct MixedAdEngine;

#[async_trait]
impl Engine for MixedAdEngine {
    fn id(&self) -> &str {
        "mixed"
    }

    async fn search(&self, _ctx: &SearchCtx, _q: &Query) -> Result<Vec<RawHit>, EngineError> {
        Ok(vec![
            RawHit {
                url: "https://ad.doubleclick.net/clk?id=1".into(),
                title: "Sponsored Ad".into(),
                snippet: "Buy now".into(),
                rank: 1,
                engine: "mixed".into(),
            },
            RawHit {
                url: "https://duckduckgo.com/y.js?ad_domain=foo.example".into(),
                title: "DDG Ad".into(),
                snippet: "Ad".into(),
                rank: 2,
                engine: "mixed".into(),
            },
            RawHit {
                url: "https://docs.rs/tokio".into(),
                title: "Tokio docs".into(),
                snippet: "Async runtime".into(),
                rank: 3,
                engine: "mixed".into(),
            },
        ])
    }
}

#[tokio::test]
async fn adblock_filters_ad_hits_from_partial_and_final() {
    let engines: Vec<Arc<dyn Engine>> = vec![Arc::new(MixedAdEngine)];
    let breakers = Arc::new(BreakerRegistry::new(3, Duration::from_secs(60)));
    let rate = Arc::new(RateLimiter::new(0));
    let adblock = Arc::new(AdblockEngine::with_builtin());
    let ctx = SearchCtx {
        deadline: Instant::now() + Duration::from_millis(500),
        per_engine_timeout: Duration::from_millis(200),
        max_hits: 10,
        http: Arc::new(HttpClient::new(Duration::from_secs(1), 1024 * 1024, None).unwrap()),
        cancel: CancellationToken::new(),
        limit: Arc::new(Semaphore::new(8)),
        breakers,
        rate,
        adblock: adblock.clone(),
    };
    let q = Query::new("tokio", vec!["mixed".into()], 1, SafeSearch::Off);
    let (tx, mut rx) = mpsc::channel(16);

    let outcome = execute(engines, ctx, q, tx).await;
    assert_eq!(outcome.ads_blocked, 2);
    assert_eq!(outcome.hits.len(), 1);
    assert_eq!(outcome.hits[0].url, "https://docs.rs/tokio");
    assert_eq!(adblock.blocked_count(), 2);

    let mut partial_hits = Vec::new();
    while let Ok(ev) = rx.try_recv() {
        if let SearchEvent::Partial { hits, .. } = ev {
            partial_hits.extend(hits);
        }
    }
    assert_eq!(partial_hits.len(), 1);
    assert_eq!(partial_hits[0].url, "https://docs.rs/tokio");
}
