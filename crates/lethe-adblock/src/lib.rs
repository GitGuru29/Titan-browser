//! Ad and tracker blocking engine for Lethe.
//!
//! Supports EasyList/AdBlock Plus domain rules (`||domain^`), path/wildcard
//! rules, `@@` exception rules, `$important`, `$domain=...`, and hosts-file
//! blocklists (`0.0.0.0 ...` / `127.0.0.1 ...`). Matching is O(domain labels)
//! for domain rules and zero-regex for path patterns.

mod lists;
mod parser;

use std::path::PathBuf;
use std::sync::atomic::{AtomicU64, Ordering};

use parser::{host_matches_suffix, ParsedRules};
use thiserror::Error;
use url::Url;

pub use lists::DEFAULT_RULES;

#[derive(Debug, Error)]
pub enum AdblockError {
    #[error("failed to read filter file {path}: {source}")]
    Io {
        path: String,
        #[source]
        source: std::io::Error,
    },
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum BlockDecision {
    Allowed,
    Blocked { rule: String },
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AdblockStats {
    pub enabled: bool,
    pub domain_rules: usize,
    pub pattern_rules: usize,
    pub exception_rules: usize,
    pub total_rules: usize,
    pub blocked_total: u64,
}

/// Fast, stateless URL filter engine with a privacy-safe blocked counter.
pub struct AdblockEngine {
    enabled: bool,
    parsed: ParsedRules,
    blocked_total: AtomicU64,
}

impl Default for AdblockEngine {
    fn default() -> Self {
        Self::with_builtin()
    }
}

impl AdblockEngine {
    /// Disabled / empty engine (allows every URL).
    pub fn disabled() -> Self {
        Self {
            enabled: false,
            parsed: ParsedRules::default(),
            blocked_total: AtomicU64::new(0),
        }
    }

    /// Enabled engine loaded with the curated built-in ad/tracker list.
    pub fn with_builtin() -> Self {
        let mut engine = Self {
            enabled: true,
            parsed: ParsedRules::default(),
            blocked_total: AtomicU64::new(0),
        };
        engine.add_rules(DEFAULT_RULES);
        engine
    }

    /// Enabled engine loaded solely from `rules`.
    pub fn from_rules(rules: &str) -> Self {
        let mut engine = Self {
            enabled: true,
            parsed: ParsedRules::default(),
            blocked_total: AtomicU64::new(0),
        };
        engine.add_rules(rules);
        engine
    }

    /// Build from config flags, optional local filter files, custom inline rules,
    /// and allowlist domains/rules.
    pub fn build(
        enabled: bool,
        use_builtin: bool,
        filter_files: &[String],
        custom_rules: &[String],
        allowlist: &[String],
    ) -> Result<Self, AdblockError> {
        if !enabled {
            return Ok(Self::disabled());
        }

        let mut engine = Self {
            enabled: true,
            parsed: ParsedRules::default(),
            blocked_total: AtomicU64::new(0),
        };

        if use_builtin {
            engine.add_rules(DEFAULT_RULES);
        }

        for path in filter_files {
            let trimmed = path.trim();
            if trimmed.is_empty() {
                continue;
            }
            let content = std::fs::read_to_string(PathBuf::from(trimmed)).map_err(|source| {
                AdblockError::Io {
                    path: trimmed.to_string(),
                    source,
                }
            })?;
            engine.add_rules(&content);
        }

        for rule in custom_rules {
            engine.add_rules(rule);
        }

        for entry in allowlist {
            let trimmed = entry.trim();
            if trimmed.is_empty() {
                continue;
            }
            if trimmed.starts_with("@@") {
                engine.add_rules(trimmed);
            } else {
                engine.add_rules(&format!("@@||{trimmed}^"));
            }
        }

        Ok(engine)
    }

    /// Parse and append rules in ABP or hosts-file format, returning the number
    /// of new rules ingested.
    pub fn add_rules(&mut self, rules: &str) -> usize {
        self.parsed.ingest(rules)
    }

    pub fn is_enabled(&self) -> bool {
        self.enabled
    }

    /// Check whether `raw_url` should be blocked by the filter rules.
    pub fn check(&self, raw_url: &str) -> BlockDecision {
        if !self.enabled {
            return BlockDecision::Allowed;
        }
        let Ok(url) = Url::parse(raw_url) else {
            return BlockDecision::Allowed;
        };
        let Some(host_raw) = url.host_str() else {
            return BlockDecision::Allowed;
        };

        let host = host_raw.trim_end_matches('.').to_ascii_lowercase();
        let url_lower = url.as_str().to_ascii_lowercase();
        let path_and_query = match url.query() {
            Some(q) => format!("{}?{}", url.path(), q).to_ascii_lowercase(),
            None => url.path().to_ascii_lowercase(),
        };

        // 1. `$important` block rules override normal exceptions.
        if let Some(domain) = match_domain_labels(&host, &self.parsed.important_domains) {
            return BlockDecision::Blocked {
                rule: format!("||{domain}^$important"),
            };
        }
        for rule in self
            .parsed
            .block_patterns
            .iter()
            .filter(|r| r.important)
        {
            if rule.matches(&url_lower, &host, &path_and_query) {
                return BlockDecision::Blocked {
                    rule: rule.raw.clone(),
                };
            }
        }

        // 2. Allowlist exceptions (`@@`).
        if match_domain_labels(&host, &self.parsed.allow_domains).is_some() {
            return BlockDecision::Allowed;
        }
        for rule in &self.parsed.allow_patterns {
            if rule.matches(&url_lower, &host, &path_and_query) {
                return BlockDecision::Allowed;
            }
        }

        // 3. Standard domain and pattern block rules.
        if let Some(domain) = match_domain_labels(&host, &self.parsed.block_domains) {
            return BlockDecision::Blocked {
                rule: format!("||{domain}^"),
            };
        }
        for rule in self
            .parsed
            .block_patterns
            .iter()
            .filter(|r| !r.important)
        {
            if rule.matches(&url_lower, &host, &path_and_query) {
                return BlockDecision::Blocked {
                    rule: rule.raw.clone(),
                };
            }
        }

        BlockDecision::Allowed
    }

    pub fn is_blocked(&self, raw_url: &str) -> bool {
        matches!(self.check(raw_url), BlockDecision::Blocked { .. })
    }

    /// Check URL and increment the privacy-safe blocked counter when blocked.
    pub fn check_and_record(&self, raw_url: &str) -> BlockDecision {
        let decision = self.check(raw_url);
        if matches!(decision, BlockDecision::Blocked { .. }) {
            self.blocked_total.fetch_add(1, Ordering::Relaxed);
        }
        decision
    }

    pub fn record_blocked(&self, count: u64) {
        if count > 0 {
            self.blocked_total.fetch_add(count, Ordering::Relaxed);
        }
    }

    pub fn blocked_count(&self) -> u64 {
        self.blocked_total.load(Ordering::Relaxed)
    }

    pub fn stats(&self) -> AdblockStats {
        let domain_rules =
            self.parsed.block_domains.len() + self.parsed.important_domains.len();
        let pattern_rules = self.parsed.block_patterns.len();
        let exception_rules =
            self.parsed.allow_domains.len() + self.parsed.allow_patterns.len();
        AdblockStats {
            enabled: self.enabled,
            domain_rules,
            pattern_rules,
            exception_rules,
            total_rules: domain_rules + pattern_rules + exception_rules,
            blocked_total: self.blocked_count(),
        }
    }
}

fn match_domain_labels<'a>(
    host: &'a str,
    set: &std::collections::HashSet<Box<str>>,
) -> Option<&'a str> {
    if set.is_empty() {
        return None;
    }
    let mut candidate = host;
    loop {
        if set.contains(candidate) {
            return Some(candidate);
        }
        let dot = candidate.find('.')?;
        candidate = &candidate[dot + 1..];
    }
}

/// Helper for checking whether a host belongs to a domain suffix.
pub fn host_matches(host: &str, suffix: &str) -> bool {
    let host = host.trim_end_matches('.').to_ascii_lowercase();
    let suffix = suffix.trim_end_matches('.').to_ascii_lowercase();
    host_matches_suffix(&host, &suffix)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn blocks_builtin_ad_networks_and_search_redirectors() {
        let engine = AdblockEngine::with_builtin();
        assert!(engine.is_blocked("https://ad.doubleclick.net/ddm/clk"));
        assert!(engine.is_blocked("https://duckduckgo.com/y.js?ad_domain=example.com"));
        assert!(engine.is_blocked("https://www.google.com/aclk?sa=l&ai=xyz"));
        assert!(!engine.is_blocked("https://duckduckgo.com/?q=rust"));
        assert!(!engine.is_blocked("https://en.wikipedia.org/wiki/Rust"));
    }

    #[test]
    fn parses_hosts_file_and_ignores_comments_and_cosmetic_rules() {
        let rules = r#"
            ! Comment
            # Another comment
            [Adblock Plus 2.0]
            example.com##.ad-banner
            example.com#@#.ad-banner
            0.0.0.0 localhost
            0.0.0.0 ads.tracker.example
            127.0.0.1 pixel.metrics.example # inline comment
        "#;
        let engine = AdblockEngine::from_rules(rules);
        assert!(engine.is_blocked("https://ads.tracker.example/beacon.js"));
        assert!(engine.is_blocked("https://sub.pixel.metrics.example/p"));
        assert!(!engine.is_blocked("http://localhost:8080/"));
        assert!(!engine.is_blocked("https://example.com/article"));
    }

    #[test]
    fn supports_domain_boundaries_wildcards_and_exceptions() {
        let rules = r#"
            ||ads.example^
            ||cdn.example/banners/*
            */sponsored/*
            @@||clean.ads.example^
            @@||cdn.example/banners/logo.png
            ||forced.ads.example^$important
            @@||forced.ads.example^
        "#;
        let engine = AdblockEngine::from_rules(rules);

        // Domain boundary: `notads.example` must NOT match `||ads.example^`.
        assert!(engine.is_blocked("https://ads.example/click"));
        assert!(engine.is_blocked("https://sub.ads.example/click"));
        assert!(!engine.is_blocked("https://notads.example/click"));

        // Exception beats normal block rule.
        assert!(!engine.is_blocked("https://clean.ads.example/ok"));

        // `$important` beats normal exception.
        assert!(engine.is_blocked("https://forced.ads.example/ad"));

        // Domain + path pattern + path exception.
        assert!(engine.is_blocked("https://cdn.example/banners/promo.jpg"));
        assert!(!engine.is_blocked("https://cdn.example/banners/logo.png"));
        assert!(!engine.is_blocked("https://cdn.example/images/hero.jpg"));

        // Generic wildcard path.
        assert!(engine.is_blocked("https://news.example/sponsored/post-1"));
    }

    #[test]
    fn supports_domain_option_scoping_and_custom_allowlist_and_counters() {
        let engine = AdblockEngine::build(
            true,
            false,
            &[],
            &[
                "/promo.js$domain=shop.example|~safe.shop.example".to_string(),
                "||tracker.example^".to_string(),
            ],
            &["tracker.example".to_string()],
        )
        .unwrap();

        assert!(engine.is_blocked("https://shop.example/promo.js"));
        assert!(!engine.is_blocked("https://safe.shop.example/promo.js"));
        assert!(!engine.is_blocked("https://blog.example/promo.js"));
        assert!(!engine.is_blocked("https://tracker.example/hit"));

        assert_eq!(engine.blocked_count(), 0);
        assert!(matches!(
            engine.check_and_record("https://shop.example/promo.js"),
            BlockDecision::Blocked { .. }
        ));
        assert_eq!(engine.blocked_count(), 1);
        assert!(engine.stats().total_rules >= 3);
    }

    #[test]
    fn disabled_engine_allows_all_urls() {
        let engine = AdblockEngine::disabled();
        assert!(!engine.is_enabled());
        assert!(!engine.is_blocked("https://doubleclick.net/ad"));
    }
}
