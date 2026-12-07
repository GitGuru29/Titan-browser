//! Lethe core: types, engine trait, orchestration and ranking.

pub mod breaker;
pub mod orchestrator;
pub mod rank;
pub mod rate;
pub mod types;

pub use breaker::BreakerRegistry;
pub use lethe_adblock::AdblockEngine;
pub use orchestrator::{execute, EngineStat, SearchEvent, SearchOutcome};
pub use rate::RateLimiter;
pub use types::{
    normalize_text, Capabilities, Engine, EngineError, FusedHit, Query, RawHit, SafeSearch,
    SearchCtx, SourceRank,
};
