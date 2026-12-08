//! Wikipedia MediaWiki search API adapter.
//!
//! Queries `https://{lang}.wikipedia.org/w/api.php` (or a configured `base_url`)
//! with no API key required.

use async_trait::async_trait;
use lethe_core::{Capabilities, Engine, EngineError, Query, RawHit, SearchCtx};

use super::common::{send_and_read, strip_tags, unescape_html};

pub struct WikipediaEngine {
    name: String,
    base_url: String,
    weight: f32,
}

impl WikipediaEngine {
    pub fn new(
        name: String,
        language: Option<&str>,
        base_url: Option<String>,
        weight: f32,
    ) -> Self {
        let lang = sanitize_language(language.unwrap_or("en"));
        let base_url = base_url
            .map(|u| u.trim_end_matches('/').to_string())
            .filter(|u| !u.is_empty())
            .unwrap_or_else(|| format!("https://{lang}.wikipedia.org"));
        Self {
            name,
            base_url,
            weight,
        }
    }
}

#[async_trait]
impl Engine for WikipediaEngine {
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
        let limit = ctx.max_hits.clamp(1, 50);
        let limit_str = limit.to_string();
        let endpoint = format!("{}/w/api.php", self.base_url);

        let mut request = ctx
            .http
            .client()
            .get(endpoint)
            .query(&[
                ("action", "query"),
                ("list", "search"),
                ("srsearch", q.raw.as_str()),
                ("srlimit", limit_str.as_str()),
                ("srprop", "snippet"),
                ("utf8", "1"),
                ("format", "json"),
            ])
            .header("Accept", "application/json");

        if q.page > 1 {
            let offset = (q.page.saturating_sub(1) as usize) * limit;
            let offset_str = offset.to_string();
            request = request.query(&[("sroffset", offset_str.as_str())]);
        }

        let body = send_and_read(ctx, request).await?;
        parse(&body, &self.name, &self.base_url, ctx.max_hits).map_err(|_| EngineError::Parse)
    }
}

fn sanitize_language(raw: &str) -> String {
    let cleaned: String = raw
        .trim()
        .chars()
        .filter(|c| c.is_ascii_alphanumeric() || *c == '-')
        .collect();
    if cleaned.is_empty() {
        "en".to_string()
    } else {
        cleaned.to_ascii_lowercase()
    }
}

fn article_url(base_url: &str, title: &str) -> String {
    let slug = title.replace(' ', "_");
    if let Ok(mut url) = url::Url::parse(base_url) {
        if let Ok(mut segments) = url.path_segments_mut() {
            segments.pop_if_empty().push("wiki").push(&slug);
        }
        return url.into();
    }
    format!("{base_url}/wiki/{slug}")
}

fn parse(body: &str, engine: &str, base_url: &str, max: usize) -> Result<Vec<RawHit>, ()> {
    let value: serde_json::Value = serde_json::from_str(body).map_err(|_| ())?;
    let results = value
        .get("query")
        .and_then(|q| q.get("search"))
        .and_then(|r| r.as_array())
        .ok_or(())?;

    Ok(results
        .iter()
        .take(max)
        .enumerate()
        .filter_map(|(i, item)| {
            let title = item.get("title")?.as_str()?.trim();
            if title.is_empty() {
                return None;
            }
            let raw_snippet = item.get("snippet").and_then(|s| s.as_str()).unwrap_or("");
            let snippet = unescape_html(&strip_tags(raw_snippet)).trim().to_string();
            Some(RawHit {
                url: article_url(base_url, title),
                title: title.to_string(),
                snippet,
                rank: (i + 1) as u16,
                engine: engine.to_string(),
            })
        })
        .collect())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_mediawiki_response_and_strips_snippet_html() {
        let body = r#"{
            "query": {
                "search": [
                    {
                        "ns": 0,
                        "title": "Rust (programming language)",
                        "pageid": 30016162,
                        "snippet": "<span class=\"searchmatch\">Rust</span> is a systems &amp; memory-safe language."
                    },
                    {
                        "ns": 0,
                        "title": "",
                        "snippet": "ignored"
                    }
                ]
            }
        }"#;

        let hits = parse(body, "wikipedia", "https://en.wikipedia.org", 10).unwrap();
        assert_eq!(hits.len(), 1);
        assert_eq!(
            hits[0].url,
            "https://en.wikipedia.org/wiki/Rust_(programming_language)"
        );
        assert_eq!(hits[0].title, "Rust (programming language)");
        assert_eq!(hits[0].snippet, "Rust is a systems & memory-safe language.");
        assert_eq!(hits[0].rank, 1);
        assert_eq!(hits[0].engine, "wikipedia");
    }

    #[test]
    fn encodes_special_characters_in_article_url() {
        assert_eq!(
            article_url("https://en.wikipedia.org", "C++ & Rust? #1"),
            "https://en.wikipedia.org/wiki/C++_&_Rust%3F_%231"
        );
    }

    #[test]
    fn rejects_malformed_json() {
        assert!(parse("not json", "wikipedia", "https://en.wikipedia.org", 10).is_err());
        assert!(parse(
            r#"{"batchcomplete": true}"#,
            "wikipedia",
            "https://en.wikipedia.org",
            10
        )
        .is_err());
    }

    #[test]
    fn respects_max_hits() {
        let body = r#"{"query":{"search":[
            {"title":"One","snippet":"1"},
            {"title":"Two","snippet":"2"},
            {"title":"Three","snippet":"3"}
        ]}}"#;
        assert_eq!(
            parse(body, "wikipedia", "https://en.wikipedia.org", 2)
                .unwrap()
                .len(),
            2
        );
    }

    #[test]
    fn sanitizes_language_code() {
        assert_eq!(sanitize_language(" FR "), "fr");
        assert_eq!(sanitize_language("zh-yue"), "zh-yue");
        assert_eq!(sanitize_language("!!!"), "en");
    }
}
