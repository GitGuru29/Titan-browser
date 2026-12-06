//! Kagi Search JSON API adapter (`kagi.com/api/v0/search`).

use async_trait::async_trait;
use lethe_core::{Engine, EngineError, Query, RawHit, SearchCtx};

use super::common::send_and_read;

const DEFAULT_BASE_URL: &str = "https://kagi.com";

pub struct KagiEngine {
    name: String,
    base_url: String,
    api_key: String,
    weight: f32,
}

impl KagiEngine {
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
impl Engine for KagiEngine {
    fn id(&self) -> &str {
        &self.name
    }

    fn weight(&self) -> f32 {
        self.weight
    }

    async fn search(&self, ctx: &SearchCtx, q: &Query) -> Result<Vec<RawHit>, EngineError> {
        let limit = ctx.max_hits.clamp(1, 100).to_string();
        let endpoint = format!("{}/api/v0/search", self.base_url);
        let auth = format!("Bot {}", self.api_key);

        let request = ctx
            .http
            .client()
            .get(endpoint)
            .header("Authorization", auth)
            .header("Accept", "application/json")
            .query(&[("q", q.raw.as_str()), ("limit", limit.as_str())]);

        let body = send_and_read(ctx, request).await?;
        parse(&body, &self.name, ctx.max_hits).map_err(|_| EngineError::Parse)
    }
}

fn parse(body: &str, engine: &str, max: usize) -> Result<Vec<RawHit>, ()> {
    let value: serde_json::Value = serde_json::from_str(body).map_err(|_| ())?;
    let data = value.get("data").and_then(|d| d.as_array()).ok_or(())?;

    // Kagi's `data` array mixes organic results (`t == 0`) with related
    // searches (`t == 1`). Keep only organic web hits.
    Ok(data
        .iter()
        .filter(|item| item.get("t").and_then(|t| t.as_u64()) == Some(0))
        .filter_map(|item| {
            let url = item.get("url")?.as_str()?.trim();
            if url.is_empty() {
                return None;
            }
            let title = item
                .get("title")
                .and_then(|t| t.as_str())
                .unwrap_or("")
                .trim()
                .to_string();
            let snippet = item
                .get("snippet")
                .and_then(|s| s.as_str())
                .unwrap_or("")
                .trim()
                .to_string();
            Some((url.to_string(), title, snippet))
        })
        .take(max)
        .enumerate()
        .map(|(i, (url, title, snippet))| RawHit {
            url,
            title,
            snippet,
            rank: (i + 1) as u16,
            engine: engine.to_string(),
        })
        .collect())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_organic_results_and_skips_related_searches() {
        let body = r#"{
            "meta": {"id": "abc", "ms": 42},
            "data": [
                {"t": 0, "url": "https://kagi.example/1", "title": "First", "snippet": "One"},
                {"t": 1, "list": ["related query"]},
                {"t": 0, "url": "", "title": "Empty URL"},
                {"t": 0, "url": "https://kagi.example/2", "title": "Second", "snippet": "Two"}
            ]
        }"#;

        let hits = parse(body, "kagi", 10).unwrap();
        assert_eq!(hits.len(), 2);
        assert_eq!(hits[0].url, "https://kagi.example/1");
        assert_eq!(hits[0].rank, 1);
        assert_eq!(hits[1].url, "https://kagi.example/2");
        assert_eq!(hits[1].rank, 2);
        assert_eq!(hits[1].engine, "kagi");
    }

    #[test]
    fn rejects_malformed_json() {
        assert!(parse("not json", "kagi", 10).is_err());
        assert!(parse(r#"{"meta": {}}"#, "kagi", 10).is_err());
    }

    #[test]
    fn respects_max_hits() {
        let body = r#"{"data":[
            {"t":0,"url":"https://a/1","title":"1","snippet":"s1"},
            {"t":0,"url":"https://a/2","title":"2","snippet":"s2"},
            {"t":0,"url":"https://a/3","title":"3","snippet":"s3"}
        ]}"#;
        assert_eq!(parse(body, "kagi", 2).unwrap().len(), 2);
    }
}
