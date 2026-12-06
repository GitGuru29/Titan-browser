//! Engine adapters and the registry that builds them from config.

mod adapters;

pub use adapters::{DuckDuckGoEngine, MockEngine, SearxngEngine};

use std::sync::Arc;

use lethe_config::Config;
use lethe_core::Engine;

/// Build the enabled engine set. Falls back to an offline mock engine so the
/// app always starts and can be exercised without network access.
pub fn build_engines(cfg: &Config) -> Vec<Arc<dyn Engine>> {
    let mut out: Vec<Arc<dyn Engine>> = Vec::new();

    for (name, ec) in &cfg.engines {
        if !ec.enabled {
            continue;
        }
        match ec.kind.as_str() {
            "mock" => out.push(Arc::new(MockEngine::new(name.clone(), ec.weight))),
            "html" => {
                if matches!(name.as_str(), "duckduckgo" | "duckduckgo_html") {
                    out.push(Arc::new(DuckDuckGoEngine::new(ec.weight)));
                }
            }
            "searxng" => {
                if let Some(base_url) = &ec.base_url {
                    out.push(Arc::new(SearxngEngine::new(
                        name.clone(),
                        base_url.clone(),
                        ec.weight,
                        ec.categories.clone(),
                    )));
                }
            }
            // A generic JSON engine named `searx*` is treated as federation.
            "json" if name.starts_with("searx") => {
                if let Some(base_url) = &ec.base_url {
                    out.push(Arc::new(SearxngEngine::new(
                        name.clone(),
                        base_url.clone(),
                        ec.weight,
                        ec.categories.clone(),
                    )));
                }
            }
            _ => {}
        }
    }

    if out.is_empty() {
        out.push(Arc::new(MockEngine::new("mock".into(), 1.0)));
    }

    out
}
