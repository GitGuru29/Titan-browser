//! Brave Search JSON API adapter (`api.search.brave.com`).

use async_trait::async_trait;
use lethe_core::{Capabilities, Engine, EngineError, Query, RawHit, SearchCtx};

use super::common::{extract_json_hits, safe_search_label, send_and_read};

const DEFAULT_BASE_URL: &str = "https://api.search.brave.com";

pub struct BraveEngine {
    name: String,
    base_url: String,
    api_key: String,
    weight: f32,
}

impl BraveEngine {
    pub fn new(name: String, base_url: Option<String>, api_key: String, weight: f32) -> Self {
        let base_url = base_url
            .map(|u| u.trim_end_matches('/').to_string())
            .filter(|u| !u.is_empty())
            .unwrap_or_else(|| DEFAULT_BASE_URL.to_string());
        Self {
            name,
            base_url,
            api_key,
            weight,
        }
    }
}

#[async_trait]
impl Engine for BraveEngine {
    fn id(&self) -> &str {
        &self.name
    }

    fn weight(&self) -> f32 {
        self.weight
    }

    fn capabilities(&self) -> Capabilities {
        Capabilities {
            paging: true,
            ..Default::default()
        }
    }

    async fn search(&self, ctx: &SearchCtx, q: &Query) -> Result<Vec<RawHit>, EngineError> {
        let count = ctx.max_hits.clamp(1, 20).to_string();
        let safesearch = safe_search_label(q.safe_search);
        let endpoint = format!("{}/res/v1/web/search", self.base_url);

        let mut request = ctx
            .http
            .client()
            .get(endpoint)
            .header("X-Subscription-Token", &self.api_key)
            .header("Accept", "application/json")
            .query(&[
                ("q", q.raw.as_str()),
                ("count", count.as_str()),
                ("safesearch", safesearch),
            ]);

        if q.page > 1 {
            let offset = (q.page - 1).to_string();
            request = request.query(&[("offset", offset.as_str())]);
        }

        let body = send_and_read(ctx, request).await?;
        parse(&body, &self.name, ctx.max_hits).map_err(|_| EngineError::Parse)
    }
}

fn parse(body: &str, engine: &str, max: usize) -> Result<Vec<RawHit>, ()> {
    let value: serde_json::Value = serde_json::from_str(body).map_err(|_| ())?;
    let Some(results) = value
        .get("web")
        .and_then(|w| w.get("results"))
        .and_then(|r| r.as_array())
    else {
        // Brave omits the `web` key when there are zero web matches.
        return if value.get("query").is_some() {
            Ok(Vec::new())
        } else {
            Err(())
        };
    };

    Ok(extract_json_hits(
        results,
        engine,
        max,
        "url",
        "title",
        "description",
    ))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_brave_web_results() {
        let body = r#"{
            "type": "search",
            "query": {"original": "rust"},
            "web": {
                "results": [
                    {"title": "Rust Lang", "url": "https://www.rust-lang.org/", "description": "Empowering everyone."},
                    {"title": "Skip", "url": "", "description": "empty url"}
                ]
            }
        }"#;

        let hits = parse(body, "brave", 10).unwrap();
        assert_eq!(hits.len(), 1);
        assert_eq!(hits[0].url, "https://www.rust-lang.org/");
        assert_eq!(hits[0].title, "Rust Lang");
        assert_eq!(hits[0].snippet, "Empowering everyone.");
        assert_eq!(hits[0].rank, 1);
        assert_eq!(hits[0].engine, "brave");
    }

    #[test]
    fn handles_zero_results_without_web_object() {
        let body = r#"{"type":"search","query":{"original":"asdfghjkl"}}"#;
        assert!(parse(body, "brave", 10).unwrap().is_empty());
    }

    #[test]
    fn rejects_malformed() {
        assert!(parse("not json", "brave", 10).is_err());
        assert!(parse(r#"{"unexpected": true}"#, "brave", 10).is_err());
    }

    #[test]
    fn respects_max_hits() {
        let body = r#"{"web":{"results":[
            {"url":"https://a/1","title":"1","description":"d1"},
            {"url":"https://a/2","title":"2","description":"d2"},
            {"url":"https://a/3","title":"3","description":"d3"}
        ]}}"#;
        assert_eq!(parse(body, "brave", 2).unwrap().len(), 2);
    }
}
