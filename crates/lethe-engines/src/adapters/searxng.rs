//! SearXNG federation adapter.
//!
//! Points at another SearXNG (or Lethe) instance's JSON API. One adapter
//! multiplies coverage without adding fragile scrapers — point it at an
//! instance you trust.

use async_trait::async_trait;
use lethe_core::{Engine, EngineError, Query, RawHit, SearchCtx};

use super::common::{extract_json_hits, send_and_read};

pub struct SearxngEngine {
    name: String,
    base_url: String,
    weight: f32,
    categories: Vec<String>,
}

impl SearxngEngine {
    pub fn new(name: String, base_url: String, weight: f32, categories: Vec<String>) -> Self {
        Self {
            name,
            base_url,
            weight,
            categories,
        }
    }
}

#[async_trait]
impl Engine for SearxngEngine {
    fn id(&self) -> &str {
        &self.name
    }

    fn weight(&self) -> f32 {
        self.weight
    }

    async fn search(&self, ctx: &SearchCtx, q: &Query) -> Result<Vec<RawHit>, EngineError> {
        let endpoint = format!("{}/search", self.base_url.trim_end_matches('/'));
        let mut request = ctx
            .http
            .client()
            .get(endpoint)
            .query(&[("q", q.raw.as_str()), ("format", "json")]);

        if !self.categories.is_empty() {
            request = request.query(&[("categories", self.categories.join(","))]);
        }

        let body = send_and_read(ctx, request).await?;

        parse(&body, &self.name, ctx.max_hits).map_err(|_| EngineError::Parse)
    }
}

fn parse(body: &str, engine: &str, max: usize) -> Result<Vec<RawHit>, ()> {
    let value: serde_json::Value = serde_json::from_str(body).map_err(|_| ())?;
    let results = value.get("results").and_then(|r| r.as_array()).ok_or(())?;

    Ok(extract_json_hits(
        results,
        engine,
        max,
        "url",
        "title",
        "content",
    ))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_results_array() {
        let body = r#"{
            "results": [
                {"url": "https://a.example/1", "title": "First", "content": "one"},
                {"url": "https://b.example/2", "title": "Second", "content": "two"},
                {"url": "", "title": "skip empty"}
            ]
        }"#;
        let hits = parse(body, "searxng", 10).unwrap();
        assert_eq!(hits.len(), 2);
        assert_eq!(hits[0].rank, 1);
        assert_eq!(hits[0].engine, "searxng");
        assert_eq!(hits[1].url, "https://b.example/2");
    }

    #[test]
    fn rejects_malformed() {
        assert!(parse("not json", "searxng", 10).is_err());
        assert!(parse(r#"{"answer": []}"#, "searxng", 10).is_err());
    }

    #[test]
    fn respects_max() {
        let body = r#"{"results":[
            {"url":"https://a/1","title":"1"},
            {"url":"https://a/2","title":"2"},
            {"url":"https://a/3","title":"3"}
        ]}"#;
        assert_eq!(parse(body, "searxng", 2).unwrap().len(), 2);
    }
}
