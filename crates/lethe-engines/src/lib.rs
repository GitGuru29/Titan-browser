//! Engine adapters and the registry that builds them from config.

mod adapters;

pub use adapters::{
    BraveEngine, DuckDuckGoEngine, KagiEngine, MarginaliaEngine, MockEngine, MojeekEngine,
    SearxngEngine, WikipediaEngine,
};

use std::sync::Arc;

use adapters::common::resolve_api_key;
use lethe_config::Config;
use lethe_core::Engine;

fn require_key_or_warn(
    name: &str,
    configured_env: Option<&str>,
    default_env: &str,
) -> Option<String> {
    let env_name = configured_env.unwrap_or(default_env);
    let key = resolve_api_key(Some(env_name));
    if key.is_none() {
        tracing::warn!(engine = %name, env = env_name, "API key env var not set; skipping engine");
    }
    key
}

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
            "html" if matches!(name.as_str(), "duckduckgo" | "duckduckgo_html") => {
                let endpoint = ec.base_url.clone().or_else(|| ec.website.clone());
                out.push(Arc::new(DuckDuckGoEngine::with_endpoint(
                    ec.weight, endpoint,
                )));
            }
            "searxng" => push_searxng(&mut out, name, ec),
            "json" if name.starts_with("searx") => push_searxng(&mut out, name, ec),
            "json" if name == "marginalia" => {
                let api_key = resolve_api_key(ec.api_key_env.as_deref());
                out.push(Arc::new(MarginaliaEngine::new(
                    name.clone(),
                    ec.base_url.clone(),
                    api_key,
                    ec.weight,
                )));
            }
            "json" if name == "brave" => {
                if let Some(api_key) =
                    require_key_or_warn(name, ec.api_key_env.as_deref(), "LETHE_BRAVE_KEY")
                {
                    out.push(Arc::new(BraveEngine::new(
                        name.clone(),
                        ec.base_url.clone(),
                        api_key,
                        ec.weight,
                    )));
                }
            }
            "json" if name == "mojeek" => {
                if let Some(api_key) =
                    require_key_or_warn(name, ec.api_key_env.as_deref(), "LETHE_MOJEEK_KEY")
                {
                    out.push(Arc::new(MojeekEngine::new(
                        name.clone(),
                        ec.base_url.clone(),
                        api_key,
                        ec.weight,
                    )));
                }
            }
            "json" if name == "kagi" => {
                if let Some(api_key) =
                    require_key_or_warn(name, ec.api_key_env.as_deref(), "LETHE_KAGI_KEY")
                {
                    out.push(Arc::new(KagiEngine::new(
                        name.clone(),
                        ec.base_url.clone(),
                        api_key,
                        ec.weight,
                    )));
                }
            }
            "domain" | "json" if name == "wikipedia" => {
                out.push(Arc::new(WikipediaEngine::new(
                    name.clone(),
                    ec.language.as_deref(),
                    ec.base_url.clone(),
                    ec.weight,
                )));
            }
            _ => {
                tracing::warn!(engine = %name, kind = %ec.kind, "unknown engine adapter; skipping");
            }
        }
    }

    if out.is_empty() {
        out.push(Arc::new(MockEngine::new("mock".into(), 1.0)));
    }

    out
}

fn push_searxng(out: &mut Vec<Arc<dyn Engine>>, name: &str, ec: &lethe_config::EngineConfig) {
    if let Some(base_url) = &ec.base_url {
        out.push(Arc::new(SearxngEngine::new(
            name.to_string(),
            base_url.clone(),
            ec.weight,
            ec.categories.clone(),
        )));
    } else {
        tracing::warn!(engine = %name, "searxng engine enabled without base_url; skipping");
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use lethe_config::EngineConfig;
    use std::collections::BTreeMap;

    #[test]
    fn builds_keyless_json_and_domain_adapters_and_skips_missing_key_adapters() {
        let mut engines = BTreeMap::new();
        engines.insert(
            "wikipedia".into(),
            EngineConfig {
                enabled: true,
                kind: "domain".into(),
                language: Some("de".into()),
                ..Default::default()
            },
        );
        engines.insert(
            "marginalia".into(),
            EngineConfig {
                enabled: true,
                kind: "json".into(),
                ..Default::default()
            },
        );
        engines.insert(
            "brave".into(),
            EngineConfig {
                enabled: true,
                kind: "json".into(),
                api_key_env: Some("LETHE_TEST_NONEXISTENT_BRAVE_KEY".into()),
                ..Default::default()
            },
        );
        engines.insert(
            "mojeek".into(),
            EngineConfig {
                enabled: true,
                kind: "json".into(),
                api_key_env: Some("LETHE_TEST_NONEXISTENT_MOJEEK_KEY".into()),
                ..Default::default()
            },
        );
        engines.insert(
            "kagi".into(),
            EngineConfig {
                enabled: true,
                kind: "json".into(),
                api_key_env: Some("LETHE_TEST_NONEXISTENT_KAGI_KEY".into()),
                ..Default::default()
            },
        );

        let cfg = Config {
            engines,
            ..Default::default()
        };
        let built = build_engines(&cfg);
        let ids: Vec<&str> = built.iter().map(|e| e.id()).collect();
        assert_eq!(ids, vec!["marginalia", "wikipedia"]);
    }

    #[test]
    fn falls_back_to_mock_when_nothing_enabled() {
        let cfg = Config {
            engines: BTreeMap::new(),
            ..Default::default()
        };
        let built = build_engines(&cfg);
        assert_eq!(built.len(), 1);
        assert_eq!(built[0].id(), "mock");
    }
}
