//! Opt-in, SSRF-guarded media proxy (`GET /proxy/media?url=...`).
//!
//! Disabled by default (`ui.load_remote_media = false`). When enabled:
//! - rejects non-http(s) URLs, embedded credentials, and non-allowlisted hosts,
//! - resolves DNS and rejects private/loopback/link-local/reserved IPs,
//! - pins the resolved public socket address to defeat DNS rebinding,
//! - disables redirects and cookies,
//! - restricts responses to safe raster image MIME types under a 1 MiB cap.

use std::net::{IpAddr, Ipv4Addr, Ipv6Addr, SocketAddr};
use std::time::Duration;

use axum::body::Body;
use axum::extract::{Query as QueryParams, State};
use axum::http::{header, HeaderValue, StatusCode};
use axum::response::{IntoResponse, Response};
use futures::StreamExt;
use lethe_adblock::BlockDecision;
use lethe_config::EgressMode;
use serde::Deserialize;
use url::Url;

use crate::AppState;

const MAX_MEDIA_BYTES: usize = 1_048_576;

const ALLOWED_IMAGE_MIMES: &[&str] = &[
    "image/png",
    "image/jpeg",
    "image/webp",
    "image/gif",
    "image/x-icon",
    "image/vnd.microsoft.icon",
];

#[derive(Debug, Deserialize)]
pub(crate) struct MediaParams {
    url: Option<String>,
}

pub(crate) async fn proxy_media(
    State(state): State<AppState>,
    QueryParams(params): QueryParams<MediaParams>,
) -> Response {
    if !state.config.ui.load_remote_media {
        return (StatusCode::FORBIDDEN, "remote media proxy is disabled").into_response();
    }

    let raw_url = params.url.as_deref().unwrap_or("").trim();
    let parsed = match parse_target_url(raw_url, &state.config.ui.media_proxy_allowlist) {
        Ok(u) => u,
        Err((status, msg)) => return (status, msg).into_response(),
    };

    if state.config.adblock.enabled
        && state.config.adblock.block_media_proxy
        && matches!(
            state.adblock.check_and_record(parsed.as_str()),
            BlockDecision::Blocked { .. }
        )
    {
        return (StatusCode::FORBIDDEN, "blocked by adblock engine").into_response();
    }

    let host = parsed.host_str().unwrap_or("");
    let port = parsed.port_or_known_default().unwrap_or(443);

    let client = match build_media_client(&state, host, port).await {
        Ok(c) => c,
        Err((status, msg)) => return (status, msg).into_response(),
    };

    let upstream = match client
        .get(parsed.as_str())
        .header(
            "Accept",
            "image/png,image/jpeg,image/webp,image/gif,image/x-icon",
        )
        .send()
        .await
    {
        Ok(r) => r,
        Err(_) => return (StatusCode::BAD_GATEWAY, "upstream media fetch failed").into_response(),
    };

    if !upstream.status().is_success() {
        return (
            StatusCode::BAD_GATEWAY,
            "upstream returned non-success status",
        )
            .into_response();
    }

    let mime = upstream
        .headers()
        .get(header::CONTENT_TYPE)
        .and_then(|v| v.to_str().ok())
        .map(|s| {
            s.split(';')
                .next()
                .unwrap_or("")
                .trim()
                .to_ascii_lowercase()
        })
        .unwrap_or_default();

    if !is_allowed_image_mime(&mime) {
        return (
            StatusCode::UNSUPPORTED_MEDIA_TYPE,
            "unsupported media content-type",
        )
            .into_response();
    }

    let cap = state.config.http.max_body_bytes.min(MAX_MEDIA_BYTES);
    let mut stream = upstream.bytes_stream();
    let mut bytes = Vec::new();
    while let Some(chunk) = stream.next().await {
        let Ok(chunk) = chunk else {
            return (StatusCode::BAD_GATEWAY, "upstream media stream error").into_response();
        };
        if bytes.len() + chunk.len() > cap {
            return (StatusCode::PAYLOAD_TOO_LARGE, "media exceeded size cap").into_response();
        }
        bytes.extend_from_slice(&chunk);
    }

    let mut resp = Response::new(Body::from(bytes));
    *resp.status_mut() = StatusCode::OK;
    if let Ok(ct) = HeaderValue::from_str(&mime) {
        resp.headers_mut().insert(header::CONTENT_TYPE, ct);
    }
    resp.headers_mut().insert(
        header::CACHE_CONTROL,
        HeaderValue::from_static("private, max-age=300"),
    );
    resp.headers_mut().insert(
        header::X_CONTENT_TYPE_OPTIONS,
        HeaderValue::from_static("nosniff"),
    );
    resp
}

fn parse_target_url(raw: &str, allowlist: &[String]) -> Result<Url, (StatusCode, &'static str)> {
    if raw.is_empty() {
        return Err((StatusCode::BAD_REQUEST, "missing url parameter"));
    }
    let url = Url::parse(raw).map_err(|_| (StatusCode::BAD_REQUEST, "invalid url"))?;
    if !matches!(url.scheme(), "http" | "https") {
        return Err((StatusCode::BAD_REQUEST, "only http(s) URLs are allowed"));
    }
    if !url.username().is_empty() || url.password().is_some() {
        return Err((
            StatusCode::BAD_REQUEST,
            "embedded URL credentials are rejected",
        ));
    }
    let Some(host) = url.host_str() else {
        return Err((StatusCode::BAD_REQUEST, "missing host"));
    };
    if is_blocked_hostname(host) {
        return Err((StatusCode::FORBIDDEN, "blocked internal hostname"));
    }
    if !host_allowed(host, allowlist) {
        return Err((StatusCode::FORBIDDEN, "host not in media_proxy_allowlist"));
    }
    if let Ok(ip) = host.trim_matches(['[', ']']).parse::<IpAddr>() {
        if !is_public_ip(ip) {
            return Err((StatusCode::FORBIDDEN, "non-public IP addresses are blocked"));
        }
    }
    Ok(url)
}

async fn build_media_client(
    state: &AppState,
    host: &str,
    port: u16,
) -> Result<reqwest::Client, (StatusCode, &'static str)> {
    let timeout = Duration::from_millis(state.config.http.connect_timeout_ms);
    let mut builder = reqwest::Client::builder()
        .connect_timeout(timeout)
        .timeout(Duration::from_secs(5))
        .redirect(reqwest::redirect::Policy::none())
        .user_agent(concat!("Lethe/", env!("CARGO_PKG_VERSION")));

    match state.config.egress.mode {
        EgressMode::Direct => {
            let addrs: Vec<SocketAddr> = tokio::net::lookup_host((host, port))
                .await
                .map_err(|_| (StatusCode::BAD_GATEWAY, "failed to resolve media host"))?
                .collect();
            if addrs.is_empty() || addrs.iter().any(|a| !is_public_ip(a.ip())) {
                return Err((StatusCode::FORBIDDEN, "resolved address is non-public"));
            }
            let pinned = addrs[0];
            builder = builder.no_proxy().resolve(host, pinned);
        }
        EgressMode::Tor | EgressMode::Proxy => {
            let proxy_url = format!("socks5h://{}", state.config.egress.socks);
            let proxy = reqwest::Proxy::all(&proxy_url)
                .map_err(|_| (StatusCode::BAD_GATEWAY, "invalid proxy configuration"))?;
            builder = builder.proxy(proxy);
        }
    }

    builder.build().map_err(|_| {
        (
            StatusCode::INTERNAL_SERVER_ERROR,
            "failed to build media client",
        )
    })
}

fn is_blocked_hostname(host: &str) -> bool {
    let lower = host.trim_end_matches('.').to_ascii_lowercase();
    lower == "localhost"
        || lower.ends_with(".localhost")
        || lower.ends_with(".local")
        || lower.ends_with(".internal")
}

fn host_allowed(host: &str, allowlist: &[String]) -> bool {
    if allowlist.is_empty() {
        return true;
    }
    let host = host.trim_end_matches('.').to_ascii_lowercase();
    allowlist.iter().any(|entry| {
        let entry = entry.trim().trim_end_matches('.').to_ascii_lowercase();
        !entry.is_empty() && (host == entry || host.ends_with(&format!(".{entry}")))
    })
}

fn is_allowed_image_mime(mime: &str) -> bool {
    ALLOWED_IMAGE_MIMES.contains(&mime)
}

pub(crate) fn is_public_ip(ip: IpAddr) -> bool {
    match ip {
        IpAddr::V4(v4) => is_public_v4(v4),
        IpAddr::V6(v6) => is_public_v6(v6),
    }
}

fn is_public_v4(v4: Ipv4Addr) -> bool {
    let [a, b, c, _] = v4.octets();
    let is_this_network = a == 0;
    let is_cgnat = a == 100 && (b & 0b1100_0000) == 64;
    let is_ietf_protocol = a == 192 && b == 0 && c == 0;
    let is_benchmarking = a == 198 && (b == 18 || b == 19);
    let is_reserved = a >= 240;

    !v4.is_private()
        && !v4.is_loopback()
        && !v4.is_link_local()
        && !v4.is_unspecified()
        && !v4.is_broadcast()
        && !v4.is_multicast()
        && !v4.is_documentation()
        && !is_this_network
        && !is_cgnat
        && !is_ietf_protocol
        && !is_benchmarking
        && !is_reserved
}

fn is_public_v6(v6: Ipv6Addr) -> bool {
    if let Some(mapped) = v6.to_ipv4_mapped() {
        return is_public_v4(mapped);
    }
    let seg = v6.segments();
    let is_ula = (seg[0] & 0xfe00) == 0xfc00;
    let is_link_local = (seg[0] & 0xffc0) == 0xfe80;
    let is_documentation = seg[0] == 0x2001 && seg[1] == 0x0db8;

    !v6.is_loopback()
        && !v6.is_unspecified()
        && !v6.is_multicast()
        && !is_ula
        && !is_link_local
        && !is_documentation
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn public_ip_rejects_private_loopback_link_local_and_mapped_ranges() {
        let blocked = [
            "127.0.0.1",
            "10.0.0.1",
            "172.16.0.1",
            "192.168.1.1",
            "169.254.169.254",
            "100.64.0.1",
            "0.0.0.0",
            "224.0.0.1",
            "255.255.255.255",
            "::1",
            "::",
            "fe80::1",
            "fc00::1",
            "fd12:3456::1",
            "::ffff:127.0.0.1",
            "::ffff:169.254.169.254",
        ];
        for raw in blocked {
            let ip: IpAddr = raw.parse().unwrap();
            assert!(!is_public_ip(ip), "expected {raw} to be blocked");
        }

        let allowed = ["93.184.216.34", "1.1.1.1", "2606:4700:4700::1111"];
        for raw in allowed {
            let ip: IpAddr = raw.parse().unwrap();
            assert!(is_public_ip(ip), "expected {raw} to be allowed");
        }
    }

    #[test]
    fn validates_target_urls_and_allowlist() {
        assert!(parse_target_url("file:///etc/passwd", &[]).is_err());
        assert!(parse_target_url("http://user:pass@example.com/a.png", &[]).is_err());
        assert!(parse_target_url("http://localhost/a.png", &[]).is_err());
        assert!(parse_target_url("http://169.254.169.254/latest", &[]).is_err());
        assert!(parse_target_url("http://[::1]/a.png", &[]).is_err());

        let allow = vec!["upload.wikimedia.org".to_string()];
        assert!(parse_target_url("https://upload.wikimedia.org/a.png", &allow).is_ok());
        assert!(parse_target_url("https://evil.example/a.png", &allow).is_err());
    }

    #[test]
    fn allows_only_safe_raster_image_mimes() {
        assert!(is_allowed_image_mime("image/png"));
        assert!(is_allowed_image_mime("image/jpeg"));
        assert!(!is_allowed_image_mime("image/svg+xml"));
        assert!(!is_allowed_image_mime("text/html"));
    }
}
