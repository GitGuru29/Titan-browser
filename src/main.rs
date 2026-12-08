use std::sync::Arc;
use std::time::Duration;

use lethe_adblock::AdblockEngine;
use lethe_cache::Cache;
use lethe_config::{Config, EgressMode};
use lethe_core::{BreakerRegistry, RateLimiter};
use lethe_engines::build_engines;
use lethe_http::HttpClient;
use lethe_web::{router, AppState};
use tokio::sync::Semaphore;
use tracing_subscriber::EnvFilter;

fn main() -> Result<(), Box<dyn std::error::Error>> {
    tracing_subscriber::fmt()
        .with_env_filter(
            EnvFilter::try_from_default_env().unwrap_or_else(|_| EnvFilter::new("warn")),
        )
        .with_target(false)
        .init();

    let path = std::env::args()
        .nth(1)
        .or_else(|| std::env::var("LETHE_CONFIG").ok())
        .unwrap_or_else(|| "config/lethe.toml".to_string());

    let config = lethe_config::load_or_default(&path)?;

    let runtime = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(config.server.worker_threads)
        .enable_all()
        .build()?;

    runtime.block_on(run(config, path))
}

async fn run(config: Config, config_path: String) -> Result<(), Box<dyn std::error::Error>> {
    let proxy = match config.egress.mode {
        EgressMode::Direct => None,
        EgressMode::Tor | EgressMode::Proxy => Some(format!("socks5h://{}", config.egress.socks)),
    };

    if matches!(config.egress.mode, EgressMode::Tor) {
        lethe_http::probe_socks5(
            &config.egress.socks,
            Duration::from_millis(config.http.connect_timeout_ms),
        )
        .await
        .map_err(|e| {
            format!(
                "tor egress is configured but SOCKS5 proxy at {} failed probe (refusing direct fallback): {e}",
                config.egress.socks
            )
        })?;
    }

    if matches!(config.egress.mode, EgressMode::Tor | EgressMode::Proxy) {
        tracing::warn!(
            proxy = proxy.as_deref().unwrap_or(""),
            "routing outbound requests through a proxy"
        );
    }

    let http = Arc::new(HttpClient::new(
        Duration::from_millis(config.http.connect_timeout_ms),
        config.http.max_body_bytes,
        proxy.as_deref(),
    )?);

    let engines = Arc::new(build_engines(&config));
    let engine_ids: Vec<String> = engines.iter().map(|e| e.id().to_string()).collect();

    let cache_bytes = if config.privacy.no_cache_mode {
        0
    } else {
        config.cache.max_bytes
    };
    let cache = Arc::new(Cache::new(
        cache_bytes,
        Duration::from_secs(config.cache.ttl_secs),
    ));

    let breakers = Arc::new(BreakerRegistry::new(
        config.search.breaker_threshold,
        Duration::from_secs(config.search.breaker_cooldown_secs),
    ));
    let limit = Arc::new(Semaphore::new(config.egress.max_concurrent_requests.max(1)));
    let rate = Arc::new(RateLimiter::new(config.search.rate_limit_per_min));
    let adblock = Arc::new(AdblockEngine::build(
        config.adblock.enabled,
        config.adblock.builtin_lists,
        &config.adblock.filter_files,
        &config.adblock.custom_rules,
        &config.adblock.allowlist,
    )?);
    let adblock_rules = adblock.stats().total_rules;

    let state = AppState::new(
        Arc::new(config.clone()),
        engines,
        http,
        cache,
        breakers,
        limit,
        rate,
        adblock,
    );
    if config.server.hot_reload {
        lethe_web::spawn_sighup_reload(state.clone(), config_path.clone());
    }
    let app = router(state);

    let addr: std::net::SocketAddr = config.server.bind.parse()?;
    let listener = tokio::net::TcpListener::bind(addr).await?;

    tracing::warn!(
        %addr,
        engines = ?engine_ids,
        egress = ?config.egress.mode,
        cache_bytes,
        adblock_rules,
        hot_reload = config.server.hot_reload,
        "lethe listening"
    );

    axum::serve(listener, app).await?;
    Ok(())
}
