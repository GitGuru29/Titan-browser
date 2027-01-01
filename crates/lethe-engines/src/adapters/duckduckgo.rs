//! Best-effort DuckDuckGo HTML adapter.
//!
//! This deliberately uses a tiny hand-rolled scanner instead of a full DOM
//! parser to keep allocations and dependencies low. It is marked best-effort:
//! if upstream markup changes, `parse` returns few/no hits and the engine is
//! reported as unavailable rather than producing wrong results.

use async_trait::async_trait;
use lethe_core::{Engine, EngineError, Query, RawHit, SearchCtx};

use super::common::{send_and_read, strip_tags, unescape_html};

const DEFAULT_ENDPOINT: &str = "https://html.duckduckgo.com/html/";

pub struct DuckDuckGoEngine {
    endpoint: String,
    weight: f32,
}

impl DuckDuckGoEngine {
    pub fn new(weight: f32) -> Self {
        Self::with_endpoint(weight, None)
    }

    pub fn with_endpoint(weight: f32, endpoint: Option<String>) -> Self {
        let endpoint = endpoint
            .map(|u| u.trim().to_string())
            .filter(|u| !u.is_empty())
            .unwrap_or_else(|| DEFAULT_ENDPOINT.to_string());
        Self { endpoint, weight }
    }
}

#[async_trait]
impl Engine for DuckDuckGoEngine {
    fn id(&self) -> &str {
        "duckduckgo"
    }

    fn weight(&self) -> f32 {
        self.weight
    }

    async fn search(&self, ctx: &SearchCtx, q: &Query) -> Result<Vec<RawHit>, EngineError> {
        let request = ctx
            .http
            .client()
            .get(&self.endpoint)
            .query(&[("q", q.raw.as_str())])
            .header("Accept-Language", "en-US,en;q=0.9")
            .header(
                "Accept",
                "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8",
            );

        let body = send_and_read(ctx, request).await?;

        let hits = parse(&body, ctx.max_hits);
        if hits.is_empty() {
            // Consent pages / captchas parse to nothing.
            return Err(EngineError::Blocked);
        }
        Ok(hits)
    }
}

fn parse(html: &str, max: usize) -> Vec<RawHit> {
    let anchors = extract_anchors(html);
    let snippets = extract_snippets(html);

    anchors
        .into_iter()
        .enumerate()
        .filter_map(|(i, (url, title, is_ad))| {
            if is_ad || title.is_empty() || !url.starts_with("http") {
                return None;
            }
            Some(RawHit {
                url,
                title,
                snippet: snippets.get(i).cloned().unwrap_or_default(),
                rank: 0,
                engine: "duckduckgo".into(),
            })
        })
        .take(max)
        .enumerate()
        .map(|(idx, mut hit)| {
            hit.rank = (idx + 1) as u16;
            hit
        })
        .collect()
}

fn extract_anchors(html: &str) -> Vec<(String, String, bool)> {
    let mut out = Vec::new();
    let mut pos = 0;
    while let Some(rel) = html[pos..].find("class=\"result__a\"") {
        let marker = pos + rel;
        let Some(tag_start) = html[..marker].rfind('<') else {
            pos = marker + 1;
            continue;
        };
        let Some(tag_end_rel) = html[marker..].find('>') else {
            break;
        };
        let tag_end = marker + tag_end_rel;
        let Some(href) = extract_attr(&html[tag_start..tag_end], "href") else {
            pos = tag_end + 1;
            continue;
        };
        let text_start = tag_end + 1;
        let Some(text_end_rel) = html[text_start..].find("</a>") else {
            break;
        };
        let text_end = text_start + text_end_rel;
        let title = unescape_html(&strip_tags(&html[text_start..text_end]));
        let url = normalize_ddg_href(&unescape_html(&href));
        let container_start = html[..tag_start]
            .rfind("class=\"result ")
            .unwrap_or(tag_start);
        let is_ad = html[container_start..tag_start].contains("result--ad")
            || url.contains("duckduckgo.com/y.js")
            || url.contains("/y.js?");
        out.push((url, title, is_ad));
        pos = text_end + 4;
    }
    out
}

fn extract_snippets(html: &str) -> Vec<String> {
    let mut out = Vec::new();
    let mut pos = 0;
    while let Some(rel) = html[pos..].find("class=\"result__snippet\"") {
        let marker = pos + rel;
        let Some(tag_end_rel) = html[marker..].find('>') else {
            break;
        };
        let tag_end = marker + tag_end_rel;
        let text_start = tag_end + 1;
        let Some(text_end_rel) = html[text_start..].find("</a>") else {
            break;
        };
        let text_end = text_start + text_end_rel;
        out.push(unescape_html(&strip_tags(&html[text_start..text_end])));
        pos = text_end + 4;
    }
    out
}

fn extract_attr(tag: &str, name: &str) -> Option<String> {
    let pat = format!("{}=\"", name);
    let start = tag.find(&pat)? + pat.len();
    let rest = &tag[start..];
    let end = rest.find('"')?;
    Some(rest[..end].to_string())
}

fn normalize_ddg_href(href: &str) -> String {
    let href = href.trim();
    let absolute = if let Some(stripped) = href.strip_prefix("//") {
        format!("https://{stripped}")
    } else {
        href.to_string()
    };

    if let Ok(url) = url::Url::parse(&absolute) {
        if let Some((_, target)) = url.query_pairs().find(|(k, _)| k == "uddg") {
            return target.into_owned();
        }
        return absolute;
    }
    absolute
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_minimal_result() {
        let html = r##"
            <a rel="nofollow" class="result__a" href="https://example.com/page">Example &amp; Title</a>
            <a class="result__snippet" href="#">A short snippet about the page.</a>
        "##;
        let hits = parse(html, 10);
        assert_eq!(hits.len(), 1);
        assert_eq!(hits[0].url, "https://example.com/page");
        assert_eq!(hits[0].title, "Example & Title");
        assert!(hits[0].snippet.contains("short snippet"));
        assert_eq!(hits[0].rank, 1);
    }

    #[test]
    fn unwraps_redirect() {
        let href = "//duckduckgo.com/l/?uddg=https%3A%2F%2Fexample.com%2Fx&rut=abc";
        assert_eq!(normalize_ddg_href(href), "https://example.com/x");
    }

    #[test]
    fn handles_empty() {
        assert!(parse("", 10).is_empty());
    }

    #[test]
    fn skips_sponsored_ad_results() {
        let html = r##"
            <div class="result result--ad">
                <a class="result__a" href="https://duckduckgo.com/y.js?ad_domain=ads.example">Sponsored</a>
                <a class="result__snippet" href="#">Ad snippet</a>
            </div>
            <div class="result results_links">
                <a class="result__a" href="https://organic.example/page">Organic</a>
                <a class="result__snippet" href="#">Organic snippet</a>
            </div>
        "##;
        let hits = parse(html, 10);
        assert_eq!(hits.len(), 1);
        assert_eq!(hits[0].url, "https://organic.example/page");
        assert_eq!(hits[0].snippet, "Organic snippet");
        assert_eq!(hits[0].rank, 1);
    }
}
