//! Offline demonstration engine. Always available, deterministic, no network.

use async_trait::async_trait;
use lethe_core::{Engine, EngineError, Query, RawHit, SearchCtx};

pub struct MockEngine {
    name: String,
    weight: f32,
}

impl MockEngine {
    pub fn new(name: String, weight: f32) -> Self {
        Self { name, weight }
    }
}

#[async_trait]
impl Engine for MockEngine {
    fn id(&self) -> &str {
        &self.name
    }

    fn weight(&self) -> f32 {
        self.weight
    }

    async fn search(&self, ctx: &SearchCtx, q: &Query) -> Result<Vec<RawHit>, EngineError> {
        let slug: String = q
            .normalized
            .chars()
            .map(|c| if c.is_alphanumeric() { c } else { '-' })
            .collect();
        let slug = if slug.trim_matches('-').is_empty() {
            "result".to_string()
        } else {
            slug
        };

        let count = ctx.max_hits.clamp(1, 5);
        let hits = (0..count)
            .map(|i| {
                let n = i + 1;
                RawHit {
                    url: format!("https://example.com/{slug}/{n}"),
                    title: format!("{} — offline result {}", q.raw, n),
                    snippet: format!(
                        "This is a deterministic offline result for \"{}\" from the mock engine. \
                         Useful for testing the UI, fusion and streaming without network access.",
                        q.raw
                    ),
                    rank: n as u16,
                    engine: self.name.clone(),
                }
            })
            .collect();

        Ok(hits)
    }
}
