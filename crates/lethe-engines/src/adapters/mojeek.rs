//! Mojeek Search JSON API adapter (`api.mojeek.com`).

use async_trait::async_trait;
use lethe_core::{Capabilities, Engine, EngineError, Query, RawHit, SearchCtx};

use super::common::{extract_json_hits, send_and_read};

const DEFAULT_BASE_URL: &str = "https://api.mojeek.com";

pub struct MojeekEngine {
    name: String,
    base_url: String,
    api_key: String,
    weight: f32,
}

impl MojeekEngine {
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
impl Engine for MojeekEngine {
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
        let limit = ctx.max_hits.clamp(1, 100);
        let limit_str = limit.to_string();
        let endpoint = format!("{}/search", self.base_url);

        let mut request = ctx
            .http
            .client()
            .get(endpoint)
            .header("Accept", "application/json")
            .query(&[
                ("q", q.raw.as_str()),
                ("api_key", self.api_key.as_str()),
                ("fmt", "json"),
                ("n", limit_str.as_str()),
            ]);

        if q.page > 1 {
            let start = (q.page.saturating_sub(1) as usize) * limit + 1;
            let start_str = start.to_string();
            request = request.query(&[("s", start_str.as_str())]);
        }

        let body = send_and_read(ctx, request).await?;
        parse(&body, &self.name, ctx.max_hits)
    }
}

fn parse(body: &str, engine: &str, max: usize) -> Result<Vec<RawHit>, EngineError> {
    let value: serde_json::Value = serde_json::from_str(body).map_err(|_| EngineError::Parse)?;
    let resp = value.get("response").ok_or(EngineError::Parse)?;

    if let Some(status) = resp.get("status").and_then(|s| s.as_str()) {
        if !status.eq_ignore_ascii_case("OK") {
            let lower = status.to_ascii_lowercase();
            if lower.contains("limit") || lower.contains("rate") {
                return Err(EngineError::Blocked);
            }
            return Err(EngineError::Other(status.to_string()));
        }
    }

    let results = resp
        .get("results")
        .and_then(|r| r.as_array())
        .ok_or(EngineError::Parse)?;

    Ok(extract_json_hits(
        results, engine, max, "url", "title", "desc",
    ))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_mojeek_results() {
        let body = r#"{
            "response": {
                "status": "OK",
                "results": [
                    {"title": "Mojeek", "url": "https://www.mojeek.com/", "desc": "Independent search."},
                    {"title": "Skip", "url": ""}
                ]
            }
        }"#;

        let hits = parse(body, "mojeek", 10).unwrap();
        assert_eq!(hits.len(), 1);
        assert_eq!(hits[0].url, "https://www.mojeek.com/");
        assert_eq!(hits[0].title, "Mojeek");
        assert_eq!(hits[0].snippet, "Independent search.");
        assert_eq!(hits[0].rank, 1);
    }

    #[test]
    fn maps_rate_limit_status_to_blocked() {
        let body = r#"{"response":{"status":"ERROR: Daily Limit Reached"}}"#;
        assert!(matches!(
            parse(body, "mojeek", 10),
            Err(EngineError::Blocked)
        ));
    }

    #[test]
    fn rejects_malformed() {
        assert!(matches!(
            parse("not json", "mojeek", 10),
            Err(EngineError::Parse)
        ));
        assert!(matches!(
            parse(r#"{"results":[]}"#, "mojeek", 10),
            Err(EngineError::Parse)
        ));
    }

    #[test]
    fn respects_max_hits() {
        let body = r#"{"response":{"status":"OK","results":[
            {"url":"https://a/1","title":"1","desc":"d1"},
            {"url":"https://a/2","title":"2","desc":"d2"},
            {"url":"https://a/3","title":"3","desc":"d3"}
        ]}}"#;
        assert_eq!(parse(body, "mojeek", 2).unwrap().len(), 2);
    }
}
