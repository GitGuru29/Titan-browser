//! Privacy primitives: tracking-parameter stripping and URL canonicalization.
//!
//! These are pure functions with no I/O so they are cheap to unit test and safe
//! to call from the hot path.

use url::Url;

/// Query parameters that are known to be pure tracking and never affect content.
const TRACKING_EXACT: &[&str] = &[
    "fbclid",
    "gclid",
    "dclid",
    "gclsrc",
    "msclkid",
    "yclid",
    "mc_cid",
    "mc_eid",
    "igshid",
    "_openstat",
    "ref_src",
    "ref_url",
    "s_kwcid",
    "twclid",
    "wickedid",
    "vero_conv",
    "vero_id",
    "oly_enc_id",
    "oly_anon_id",
    "rb_clickid",
];

/// Prefixes that are almost always analytics/tracking.
const TRACKING_PREFIXES: &[&str] = &["utm_", "pk_", "mtm_", "hsa_", "matomo_", "piwik_", "itm_"];

pub fn is_tracking_param(name: &str) -> bool {
    let lower = name.to_ascii_lowercase();
    TRACKING_EXACT.contains(&lower.as_str())
        || TRACKING_PREFIXES.iter().any(|p| lower.starts_with(p))
        || lower == "utm"
}

/// Remove known tracking parameters from a URL, leaving other params intact.
/// Returns the input unchanged if it cannot be parsed.
pub fn strip_tracking_params(input: &str) -> String {
    let Ok(mut url) = Url::parse(input) else {
        return input.to_string();
    };

    let kept: Vec<(String, String)> = url
        .query_pairs()
        .filter(|(k, _)| !is_tracking_param(k))
        .map(|(k, v)| (k.into_owned(), v.into_owned()))
        .collect();

    let original_count = url.query_pairs().count();
    if kept.len() == original_count {
        return url.to_string();
    }

    if kept.is_empty() {
        url.set_query(None);
    } else {
        let mut ser = url::form_urlencoded::Serializer::new(String::new());
        for (k, v) in &kept {
            ser.append_pair(k, v);
        }
        let q = ser.finish();
        url.set_query(Some(&q));
    }
    url.to_string()
}

/// Host used for per-host result diversity. Lowercased, `www.` folded.
pub fn host_of(input: &str) -> Option<String> {
    let url = Url::parse(input).ok()?;
    let host = url.host_str()?.to_ascii_lowercase();
    Some(host.trim_start_matches("www.").to_string())
}

/// Canonical key used only for deduplication (never for display).
///
/// Deliberately ignores scheme, `www.`, the fragment, and tracking params, so
/// `http://www.example.com/a/?utm_source=x` and `https://example.com/a/` collapse.
pub fn normalize_for_dedup(input: &str) -> String {
    let Ok(url) = Url::parse(input) else {
        return input.trim().to_ascii_lowercase();
    };

    let host = url
        .host_str()
        .unwrap_or("")
        .to_ascii_lowercase()
        .trim_start_matches("www.")
        .to_string();

    let mut pairs: Vec<(String, String)> = url
        .query_pairs()
        .filter(|(k, _)| !is_tracking_param(k))
        .map(|(k, v)| (k.into_owned(), v.into_owned()))
        .collect();
    pairs.sort();

    let mut key = String::with_capacity(host.len() + url.path().len() + 16);
    key.push_str(&host);
    key.push_str(url.path());
    if !pairs.is_empty() {
        key.push('?');
        let mut ser = url::form_urlencoded::Serializer::new(String::new());
        for (k, v) in &pairs {
            ser.append_pair(k, v);
        }
        key.push_str(&ser.finish());
    }
    key
}

/// Only allow `http(s)` links to be rendered as clickable results.
pub fn safe_href(input: &str) -> String {
    match Url::parse(input) {
        Ok(u) if matches!(u.scheme(), "http" | "https") => u.to_string(),
        _ => "#".to_string(),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn strips_utm() {
        let out = strip_tracking_params("https://example.com/a?utm_source=x&id=7&fbclid=y");
        assert!(out.contains("id=7"));
        assert!(!out.contains("utm_source"));
        assert!(!out.contains("fbclid"));
    }

    #[test]
    fn keeps_meaningful_query() {
        let out = strip_tracking_params("https://example.com/search?q=rust");
        assert_eq!(out, "https://example.com/search?q=rust");
    }

    #[test]
    fn dedup_ignores_scheme_www_fragment_tracking() {
        let a = normalize_for_dedup("http://www.example.com/path/?utm_source=x#frag");
        let b = normalize_for_dedup("https://example.com/path/");
        assert_eq!(a, b);
    }

    #[test]
    fn dedup_keeps_meaningful_params_sorted() {
        assert_eq!(
            normalize_for_dedup("https://example.com/a?b=2&a=1"),
            normalize_for_dedup("https://example.com/a?a=1&b=2")
        );
    }

    #[test]
    fn host_folds_www() {
        assert_eq!(
            host_of("https://www.Example.com/x").as_deref(),
            Some("example.com")
        );
    }

    #[test]
    fn safe_href_blocks_js() {
        assert_eq!(safe_href("javascript:alert(1)"), "#");
        assert!(safe_href("https://example.com").starts_with("https://"));
    }
}
