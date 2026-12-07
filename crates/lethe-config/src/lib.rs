//! Configuration loading and validation.
//!
//! Everything is a plain `serde` struct so a single annotated TOML file is the
//! only persistent state in the whole project.

use serde::Deserialize;
use std::collections::BTreeMap;
use std::path::Path;

#[derive(Debug, thiserror::Error)]
pub enum ConfigError {
    #[error("failed to read config: {0}")]
    Io(#[from] std::io::Error),
    #[error("invalid TOML: {0}")]
    Toml(#[from] toml::de::Error),
    #[error("invalid config: {0}")]
    Invalid(String),
}

#[derive(Debug, Clone, Deserialize)]
#[serde(default)]
pub struct Config {
    pub server: ServerConfig,
    pub search: SearchConfig,
    pub cache: CacheConfig,
    pub egress: EgressConfig,
    pub http: HttpConfig,
    pub privacy: PrivacyConfig,
    pub ui: UiConfig,
    pub adblock: AdblockConfig,
    pub engines: BTreeMap<String, EngineConfig>,
}

impl Default for Config {
    fn default() -> Self {
        let mut engines = BTreeMap::new();
        engines.insert(
            "mock".to_string(),
            EngineConfig {
                enabled: true,
                kind: "mock".to_string(),
                ..EngineConfig::default()
            },
        );
        Self {
            server: ServerConfig::default(),
            search: SearchConfig::default(),
            cache: CacheConfig::default(),
            egress: EgressConfig::default(),
            http: HttpConfig::default(),
            privacy: PrivacyConfig::default(),
            ui: UiConfig::default(),
            adblock: AdblockConfig::default(),
            engines,
        }
    }
}

impl Config {
    pub fn validate(&self) -> Result<(), ConfigError> {
        if self.server.worker_threads == 0 || self.server.worker_threads > 64 {
            return Err(ConfigError::Invalid(
                "server.worker_threads must be in 1..=64".into(),
            ));
        }
        if self.search.max_hits_per_engine == 0 {
            return Err(ConfigError::Invalid(
                "search.max_hits_per_engine must be > 0".into(),
            ));
        }
        if self.search.deadline_ms == 0 {
            return Err(ConfigError::Invalid(
                "search.deadline_ms must be > 0".into(),
            ));
        }
        if self.search.max_query_len == 0 {
            return Err(ConfigError::Invalid(
                "search.max_query_len must be > 0".into(),
            ));
        }
        Ok(())
    }
}

#[derive(Debug, Clone, Deserialize)]
#[serde(default)]
pub struct ServerConfig {
    pub bind: String,
    pub worker_threads: usize,
    pub hot_reload: bool,
}

impl Default for ServerConfig {
    fn default() -> Self {
        Self {
            bind: "127.0.0.1:8080".into(),
            worker_threads: 4,
            hot_reload: true,
        }
    }
}

#[derive(Debug, Clone, Deserialize)]
#[serde(default)]
pub struct SearchConfig {
    pub deadline_ms: u64,
    pub per_engine_timeout_ms: u64,
    pub max_hits_per_engine: usize,
    pub max_engines: usize,
    pub max_query_len: usize,
    pub safe_search: SafeSearch,
    /// Consecutive failures before an engine's circuit opens.
    pub breaker_threshold: u32,
    /// How long an open circuit stays open, in seconds.
    pub breaker_cooldown_secs: u64,
    /// Per-engine request budget per minute. `0` disables rate limiting.
    pub rate_limit_per_min: u32,
}

impl Default for SearchConfig {
    fn default() -> Self {
        Self {
            deadline_ms: 4000,
            per_engine_timeout_ms: 2500,
            max_hits_per_engine: 20,
            max_engines: 8,
            max_query_len: 512,
            safe_search: SafeSearch::Moderate,
            breaker_threshold: 3,
            breaker_cooldown_secs: 60,
            rate_limit_per_min: 0,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Deserialize, Default)]
#[serde(rename_all = "lowercase")]
pub enum SafeSearch {
    Off,
    #[default]
    Moderate,
    Strict,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(default)]
pub struct CacheConfig {
    pub max_bytes: usize,
    pub ttl_secs: u64,
    pub stale_while_revalidate: bool,
}

impl Default for CacheConfig {
    fn default() -> Self {
        Self {
            max_bytes: 32 * 1024 * 1024,
            ttl_secs: 600,
            stale_while_revalidate: false,
        }
    }
}

#[derive(Debug, Clone, Deserialize)]
#[serde(default)]
pub struct EgressConfig {
    pub mode: EgressMode,
    pub socks: String,
    pub max_concurrent_requests: usize,
}

impl Default for EgressConfig {
    fn default() -> Self {
        Self {
            mode: EgressMode::Direct,
            socks: "127.0.0.1:9050".into(),
            max_concurrent_requests: 64,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Deserialize, Default)]
#[serde(rename_all = "lowercase")]
pub enum EgressMode {
    #[default]
    Direct,
    Tor,
    Proxy,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(default)]
pub struct HttpConfig {
    pub connect_timeout_ms: u64,
    pub max_body_bytes: usize,
    pub compression: Vec<String>,
    pub doh_url: Option<String>,
}

impl Default for HttpConfig {
    fn default() -> Self {
        Self {
            connect_timeout_ms: 2000,
            max_body_bytes: 1_572_864,
            compression: vec!["gzip".into(), "br".into()],
            doh_url: None,
        }
    }
}

#[derive(Debug, Clone, Deserialize)]
#[serde(default)]
pub struct PrivacyConfig {
    pub strip_trackers: bool,
    pub send_referrer: bool,
    pub debug_log_queries: bool,
    pub no_cache_mode: bool,
}

impl Default for PrivacyConfig {
    fn default() -> Self {
        Self {
            strip_trackers: true,
            send_referrer: false,
            debug_log_queries: false,
            no_cache_mode: false,
        }
    }
}

#[derive(Debug, Clone, Deserialize)]
#[serde(default)]
pub struct UiConfig {
    pub show_engine_timings: bool,
    pub load_remote_media: bool,
    pub media_proxy_allowlist: Vec<String>,
    pub theme: String,
}

impl Default for UiConfig {
    fn default() -> Self {
        Self {
            show_engine_timings: true,
            load_remote_media: false,
            media_proxy_allowlist: Vec::new(),
            theme: "auto".into(),
        }
    }
}

#[derive(Debug, Clone, Deserialize)]
#[serde(default)]
pub struct AdblockConfig {
    pub enabled: bool,
    pub builtin_lists: bool,
    pub filter_files: Vec<String>,
    pub custom_rules: Vec<String>,
    pub allowlist: Vec<String>,
    pub filter_search_results: bool,
    pub block_media_proxy: bool,
}

impl Default for AdblockConfig {
    fn default() -> Self {
        Self {
            enabled: true,
            builtin_lists: true,
            filter_files: Vec::new(),
            custom_rules: Vec::new(),
            allowlist: Vec::new(),
            filter_search_results: true,
            block_media_proxy: true,
        }
    }
}

#[derive(Debug, Clone, Deserialize)]
#[serde(default)]
pub struct EngineConfig {
    pub enabled: bool,
    pub weight: f32,
    /// `mock`, `html`, `json`, `domain`.
    pub kind: String,
    pub api_key_env: Option<String>,
    pub base_url: Option<String>,
    pub website: Option<String>,
    pub language: Option<String>,
    pub categories: Vec<String>,
}

impl Default for EngineConfig {
    fn default() -> Self {
        Self {
            enabled: false,
            weight: 1.0,
            kind: "html".into(),
            api_key_env: None,
            base_url: None,
            website: None,
            language: None,
            categories: Vec::new(),
        }
    }
}

pub fn load(path: impl AsRef<Path>) -> Result<Config, ConfigError> {
    let raw = std::fs::read_to_string(path)?;
    let cfg: Config = toml::from_str(&raw)?;
    cfg.validate()?;
    Ok(cfg)
}

/// Load `path` if it exists, otherwise return built-in defaults (mock engine).
pub fn load_or_default(path: impl AsRef<Path>) -> Result<Config, ConfigError> {
    if path.as_ref().exists() {
        load(path)
    } else {
        Ok(Config::default())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn defaults_validate() {
        Config::default().validate().unwrap();
    }

    #[test]
    fn parses_minimal_toml() {
        let cfg: Config = toml::from_str("[search]\ndeadline_ms = 1000\n").unwrap();
        assert_eq!(cfg.search.deadline_ms, 1000);
        assert_eq!(cfg.search.max_hits_per_engine, 20);
    }

    #[test]
    fn rejects_bad_workers() {
        let mut cfg = Config::default();
        cfg.server.worker_threads = 0;
        assert!(cfg.validate().is_err());
    }
}
