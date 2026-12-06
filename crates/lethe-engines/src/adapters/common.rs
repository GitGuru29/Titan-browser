//! Shared helpers used across engine adapters.

use lethe_core::{EngineError, RawHit, SafeSearch, SearchCtx};

/// Extract up to `max` `RawHit`s from a JSON result array using engine-specific field names.
pub(crate) fn extract_json_hits(
    results: &[serde_json::Value],
    engine: &str,
    max: usize,
    url_key: &str,
    title_key: &str,
    snippet_key: &str,
) -> Vec<RawHit> {
    results
        .iter()
        .take(max)
        .enumerate()
        .filter_map(|(i, item)| {
            let url = item.get(url_key)?.as_str()?.trim();
            if url.is_empty() {
                return None;
            }
            let title = item
                .get(title_key)
                .and_then(|t| t.as_str())
                .unwrap_or("")
                .trim()
                .to_string();
            let snippet = item
                .get(snippet_key)
                .and_then(|s| s.as_str())
                .unwrap_or("")
                .trim()
                .to_string();
            Some(RawHit {
                url: url.to_string(),
                title,
                snippet,
                rank: (i + 1) as u16,
                engine: engine.to_string(),
            })
        })
        .collect()
}

/// Send a prepared request and read the response body under the configured size cap.
pub(crate) async fn send_and_read(
    ctx: &SearchCtx,
    request: reqwest::RequestBuilder,
) -> Result<String, EngineError> {
    let response = request
        .send()
        .await
        .map_err(|e| EngineError::Other(e.to_string()))?;

    let status = response.status();
    match status.as_u16() {
        403 | 429 => return Err(EngineError::Blocked),
        s if !(200..300).contains(&s) => return Err(EngineError::Http(s)),
        _ => {}
    }

    ctx.http
        .read_capped(response)
        .await
        .map_err(|e| EngineError::Other(e.to_string()))
}

/// Resolve a non-empty API key from an environment variable name.
pub(crate) fn resolve_api_key(env_var: Option<&str>) -> Option<String> {
    let name = env_var?.trim();
    if name.is_empty() {
        return None;
    }
    std::env::var(name).ok().filter(|v| !v.trim().is_empty())
}

pub(crate) fn safe_search_label(mode: SafeSearch) -> &'static str {
    match mode {
        SafeSearch::Off => "off",
        SafeSearch::Moderate => "moderate",
        SafeSearch::Strict => "strict",
    }
}

pub(crate) fn strip_tags(input: &str) -> String {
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

pub(crate) fn unescape_html(input: &str) -> String {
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
