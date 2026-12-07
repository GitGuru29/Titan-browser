//! Core domain types shared by adapters, orchestration and the web layer.

use std::sync::Arc;
use std::time::Duration;

use async_trait::async_trait;
use lethe_http::HttpClient;
use serde::{Deserialize, Serialize};
use tokio::sync::Semaphore;
use tokio::time::Instant;
use tokio_util::sync::CancellationToken;

use crate::breaker::BreakerRegistry;
use crate::rate::RateLimiter;
use lethe_adblock::AdblockEngine;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum SafeSearch {
    Off,
    Moderate,
    Strict,
}

#[derive(Debug, Clone)]
pub struct Query {
    /// Query text sent upstream (case and operators preserved).
    pub raw: String,
    /// Lowercased, whitespace-collapsed form used for cache/dedup keys only.
    pub normalized: String,
    pub engine_ids: Vec<String>,
    pub page: u32,
    pub safe_search: SafeSearch,
}

impl Query {
    pub fn new(
        raw: impl Into<String>,
        engine_ids: Vec<String>,
        page: u32,
        safe_search: SafeSearch,
    ) -> Self {
        let raw = raw.into();
        let normalized = normalize_text(&raw);
        Self {
            raw,
            normalized,
            engine_ids,
            page,
            safe_search,
        }
    }
}

/// NFKC-ish normalization without pulling in a Unicode crate: trim, collapse
/// whitespace, strip control chars, lowercase.
pub fn normalize_text(input: &str) -> String {
    let mut out = String::with_capacity(input.len());
    let mut prev_space = true;
    for ch in input.chars() {
        if ch.is_control() {
            continue;
        }
        if ch.is_whitespace() {
            if !prev_space {
                out.push(' ');
                prev_space = true;
            }
        } else {
            prev_space = false;
            for lower in ch.to_lowercase() {
                out.push(lower);
            }
        }
    }
    out.trim().to_string()
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct RawHit {
    pub url: String,
    pub title: String,
    pub snippet: String,
    /// 1-based position within the originating engine's result list.
    pub rank: u16,
    pub engine: String,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct SourceRank {
    pub engine: String,
    pub rank: u16,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct FusedHit {
    pub url: String,
    /// URL with tracking parameters removed, safe to display.
    pub display_url: String,
    pub title: String,
    pub snippet: String,
    pub score: f32,
    pub sources: Vec<SourceRank>,
}

#[derive(Debug, Clone, Default)]
pub struct Capabilities {
    pub paging: bool,
    pub news: bool,
    pub images: bool,
}

#[derive(Debug, Clone, thiserror::Error)]
pub enum EngineError {
    #[error("timeout")]
    Timeout,
    #[error("blocked by upstream (captcha/consent/rate limit)")]
    Blocked,
    #[error("http status {0}")]
    Http(u16),
    #[error("could not parse response")]
    Parse,
    #[error("cancelled")]
    Cancelled,
    #[error("{0}")]
    Other(String),
}

#[derive(Clone)]
pub struct SearchCtx {
    pub deadline: Instant,
    pub per_engine_timeout: Duration,
    pub max_hits: usize,
    pub http: Arc<HttpClient>,
    pub cancel: CancellationToken,
    /// Global bound on concurrent upstream requests, shared across searches.
    pub limit: Arc<Semaphore>,
    /// Shared per-engine circuit breakers.
    pub breakers: Arc<BreakerRegistry>,
    /// Shared per-engine token-bucket rate limiter.
    pub rate: Arc<RateLimiter>,
    /// Shared ad and tracker filter engine.
    pub adblock: Arc<AdblockEngine>,
}

#[async_trait]
pub trait Engine: Send + Sync {
    /// Stable id used in config, cache keys and UI provenance.
    fn id(&self) -> &str;

    /// Fusion weight. Higher means more trust in this engine.
    fn weight(&self) -> f32 {
        1.0
    }

    fn capabilities(&self) -> Capabilities {
        Capabilities::default()
    }

    async fn search(&self, ctx: &SearchCtx, q: &Query) -> Result<Vec<RawHit>, EngineError>;
}
