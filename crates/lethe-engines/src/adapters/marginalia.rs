//! Marginalia Search JSON API adapter (`api2.marginalia-search.com`).

use async_trait::async_trait;
use lethe_core::{Capabilities, Engine, EngineError, Query, RawHit, SafeSearch, SearchCtx};

use super::common::{extract_json_hits, send_and_read};

const DEFAULT_BASE_URL: &str = "https://api2.marginalia-search.com";
const DEFAULT_API_KEY: &str = "public";

pub struct MarginaliaEngine {
    name: String,
    base_url: String,
    api_key: String,
    weight: f32,
}

impl MarginaliaEngine {
    pub fn new(
        name: String,
        base_url: Option<String>,
        api_key: Option<String>,
        weight: f32,
    ) -> Self {
        let base_url = base_url
            .map(|u| u.trim_end_matches('/').to_string())
            .filter(|u| !u.is_empty())
            .unwrap_or_else(|| DEFAULT_BASE_URL.to_string());
        let api_key = api_key
            .filter(|k| !k.trim().is_empty())
            .unwrap_or_else(|| DEFAULT_API_KEY.to_string());
        Self {
            name,
            base_url,
            api_key,
            weight,
        }
    }
}

#[async_trait]
impl Engine for MarginaliaEngine {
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
        let count = ctx.max_hits.clamp(1, 100).to_string();
        let nsfw = match q.safe_search {
            SafeSearch::Off => "0",
            SafeSearch::Moderate | SafeSearch::Strict => "1",
        };
        let endpoint = format!("{}/search", self.base_url);

        let mut request = ctx
            .http
            .client()
            .get(endpoint)
            .header("API-Key", &self.api_key)
            .header("Accept", "application/json")
            .query(&[
                ("query", q.raw.as_str()),
                ("count", count.as_str()),
                ("nsfw", nsfw),
            ]);

        if q.page > 1 {
            let page_str = q.page.to_string();
            request = request.query(&[("page", page_str.as_str())]);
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
        "description",
    ))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_marginalia_results() {
        let body = r#"{
            "query": "small web",
            "license": "CC-BY-NC-SA 4.0",
            "results": [
                {"url": "https://indie.example/a", "title": "Indie A", "description": "First indie site"},
                {"url": "", "title": "Skip empty", "description": ""},
                {"url": "https://indie.example/b", "title": "Indie B", "description": "Second indie site"}
            ]
        }"#;

        let hits = parse(body, "marginalia", 10).unwrap();
        assert_eq!(hits.len(), 2);
        assert_eq!(hits[0].url, "https://indie.example/a");
        assert_eq!(hits[0].title, "Indie A");
        assert_eq!(hits[0].snippet, "First indie site");
        assert_eq!(hits[0].rank, 1);
        assert_eq!(hits[1].url, "https://indie.example/b");
    }

    #[test]
    fn rejects_malformed() {
        assert!(parse("not json", "marginalia", 10).is_err());
        assert!(parse(r#"{"license":"CC"}"#, "marginalia", 10).is_err());
    }

    #[test]
    fn respects_max_hits() {
        let body = r#"{"results":[
            {"url":"https://a/1","title":"1","description":"d1"},
            {"url":"https://a/2","title":"2","description":"d2"},
            {"url":"https://a/3","title":"3","description":"d3"}
        ]}"#;
        assert_eq!(parse(body, "marginalia", 2).unwrap().len(), 2);
    }
}
