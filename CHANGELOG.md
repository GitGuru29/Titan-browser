# Changelog

All notable development milestones for Lethe (`v0.1.0`) up through `7ba40ff`.

## M0 & M1 — Workspace, Orchestration, and Web UI
- Multi-crate workspace (`lethe-config`, `lethe-privacy`, `lethe-cache`, `lethe-http`, `lethe-core`, `lethe-engines`, `lethe-web`, and the `lethe` binary).
- Reciprocal Rank Fusion (`rank::fuse`) with canonical URL deduplication and per-host diversity caps.
- Server-rendered fallback (`GET /search`), SSE progressive streaming (`GET /api/search/stream`), and local embedded assets (`/static/app.{css,js}`).

## M2 & M4 — Resilience & Adapters
- Per-engine circuit breakers (`BreakerRegistry`), global request concurrency semaphore, and per-engine token-bucket rate limiting (`RateLimiter`).
- Upstream adapters: `mock`, DuckDuckGo HTML (`duckduckgo`), SearXNG federation (`searxng`), Wikipedia MediaWiki API (`wikipedia`), Marginalia v2 (`marginalia`), Brave Search (`brave`), Mojeek (`mojeek`), and Kagi v0 (`kagi`).
- Orchestrator fault-injection test suite (`crates/lethe-core/tests/orchestrator_resilience.rs`) and `/healthz` open-circuit reporting.

## M3 — Privacy Hardening
- Startup SOCKS5 probe (`probe_socks5`) refusing silent fallback to direct egress when `egress.mode = "tor"`.
- UI privacy badges (egress mode, cache state, open circuits) and strict CSP / `Referrer-Policy: no-referrer` headers.
- Privacy regression tests (`crates/lethe-web/tests/privacy.rs`) verifying no outbound cookies/referer, tracker stripping, `no_cache_mode`, and redacted default logs.

## M5 — Performance & Memory Verification
- Criterion RRF fusion benchmark (`crates/lethe-core/benches/fusion.rs`).
- Release-mode memory/RSS and 10-concurrency load regression harness (`tests/rss_harness.rs`, `scripts/rss-bench.sh`) plus `scripts/smoke.sh` and `deploy/lethe.service`.

## M6 — Ad-Blocking, Pagination, Media Proxy, and Reload
- Added `lethe-adblock` (`AdblockEngine`) supporting EasyList/ABP domain/pattern/exception rules and hosts lists, wired into DuckDuckGo HTML parsing, orchestrator filtering, `/proxy/media`, `/healthz`, and UI status.
- Added SSR and SSE search pagination (`Previous` / `Next`) and an opt-in, SSRF-guarded `/proxy/media` endpoint (`ui.load_remote_media`).
- Added `SIGHUP` hot-reload for engine enable/disable flags and weights (`server.hot_reload`).
