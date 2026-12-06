//! Best-effort DuckDuckGo HTML adapter.
//!
//! This deliberately uses a tiny hand-rolled scanner instead of a full DOM
//! parser to keep allocations and dependencies low. It is marked best-effort:
//! if upstream markup changes, `parse` returns few/no hits and the engine is
//! reported as unavailable rather than producing wrong results.

use async_trait::async_trait;
use lethe_core::{Engine, EngineError, Query, RawHit, SearchCtx};

pub struct DuckDuckGoEngine {
    weight: f32,
}

impl DuckDuckGoEngine {
    pub fn new(weight: f32) -> Self {
        Self { weight }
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
        let response = ctx
            .http
            .client()
            .get("https://html.duckduckgo.com/html/")
            .query(&[("q", q.raw.as_str())])
            .header("Accept-Language", "en-US,en;q=0.9")
            .header(
                "Accept",
                "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8",
            )
            .send()
            .await
            .map_err(|e| EngineError::Other(e.to_string()))?;

        let status = response.status();
        match status.as_u16() {
            403 | 429 => return Err(EngineError::Blocked),
            s if !(200..300).contains(&s) => return Err(EngineError::Http(s)),
            _ => {}
        }

        let body = ctx
            .http
            .read_capped(response)
            .await
            .map_err(|e| EngineError::Other(e.to_string()))?;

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
        .take(max)
        .enumerate()
        .filter_map(|(i, (url, title))| {
            if title.is_empty() || !url.starts_with("http") {
                return None;
            }
            Some(RawHit {
                url,
                title,
                snippet: snippets.get(i).cloned().unwrap_or_default(),
                rank: (i + 1) as u16,
                engine: "duckduckgo".into(),
            })
        })
        .collect()
}

fn extract_anchors(html: &str) -> Vec<(String, String)> {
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
        out.push((normalize_ddg_href(&unescape_html(&href)), title));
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

fn strip_tags(input: &str) -> String {
    let mut out = String::with_capacity(input.len());
    let mut in_tag = false;
    for ch in input.chars() {
        match ch {
            '<' => in_tag = true,
            '>' => in_tag = false,
            _ if !in_tag => out.push(ch),
            _ => {}
        }
    }
    out
}

fn unescape_html(input: &str) -> String {
    let mut out = String::with_capacity(input.len());
    let bytes = input.as_bytes();
    let mut i = 0;
    while i < input.len() {
        if bytes[i] == b'&' {
            if let Some(semi) = input[i..].find(';') {
                let entity = &input[i + 1..i + semi];
                if let Some(ch) = decode_entity(entity) {
                    out.push(ch);
                    i += semi + 1;
                    continue;
                }
            }
        }
        let ch = input[i..].chars().next().unwrap();
        out.push(ch);
        i += ch.len_utf8();
    }
    out
}

fn decode_entity(entity: &str) -> Option<char> {
    match entity {
        "amp" => Some('&'),
        "lt" => Some('<'),
        "gt" => Some('>'),
        "quot" => Some('"'),
        "apos" => Some('\''),
        "nbsp" => Some(' '),
        _ => {
            if let Some(hex) = entity
                .strip_prefix("#x")
                .or_else(|| entity.strip_prefix("#X"))
            {
                u32::from_str_radix(hex, 16).ok().and_then(char::from_u32)
            } else if let Some(dec) = entity.strip_prefix('#') {
                dec.parse::<u32>().ok().and_then(char::from_u32)
            } else {
                None
            }
        }
    }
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
}
