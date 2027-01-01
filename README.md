# Titan Browser & Lethe Metasearch
# Lethe for Titan browser

This repository combines two native Linux components:
1. **Titan Browser (`browser/`)** — A high-performance, low-RAM native **C++20 / WebKitGTK** browser with a Chrome-style UI (tab strip, collapsible colored Tab Groups, pinned tabs, audio mute, smart Omnibox, Bookmarks bar, Side Panel, Downloads manager, Floating Find bar, Web Inspector, ephemeral Incognito mode, automatic Tab Sleeping, and native compiled DFA adblocking synced with `lethe-adblock`). See [`browser/README.md`](browser/README.md).
2. **Lethe (workspace root)** — A self-hosted, privacy-first **metasearch** engine in Rust. It does not crawl or
index the web — it fans a query out to several upstream engines in parallel, strips
tracking, fuses the results, and streams them to a small local web UI. Titan Browser auto-connects to (and optionally auto-spawns) Lethe as its default search engine.

- **Private by default** — no query logs, no cookies, no third-party assets, no
  client-side tracking, optional Tor egress.
- **Fast** — parallel fan-out, per-engine timeouts, and progressive streaming to the
  browser over Server-Sent Events.
- **Low RAM** — stateless design (no inverted index on disk), bounded fan-out and
  result caps, streaming parsers, byte-budgeted in-memory cache.
- **One binary + one TOML** — easy to deploy under systemd on localhost.

> Codename only. Rename the crates/binary once the feature set settles.

## Status

**M0 + M1 implemented and verified** (workspace compiles, 13 unit tests pass, server
runs and streams):

| Crate | What it does |
|---|---|
| `lethe-config` | TOML config + defaults + validation |
| `lethe-privacy` | tracker-param stripping, dedup canonicalization, safe hrefs |
| `lethe-adblock` | EasyList/ABP & hosts-file ad/tracker blocking engine (built-in + custom lists) |
| `lethe-cache` | byte-budgeted in-memory LRU with TTL |
| `lethe-http` | shared `reqwest`/rustls client, no cookies, hard body cap, proxy egress |
| `lethe-core` | domain types, `Engine` trait, orchestrator (deadline + cancellation, global concurrency limit), circuit breakers, per-engine rate limiting, RRF fusion |
| `lethe-engines` | offline `mock`, DuckDuckGo HTML, SearXNG federation, Wikipedia, Marginalia, Brave, Mojeek, and Kagi JSON adapters |
| `lethe-web` | axum server, server-rendered UI, SSE streaming API, security headers |
| `lethe` (bin) | wires config → client → engines → cache → axum |

Full design: [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md).

## Quick start

```bash
cargo run
# open http://127.0.0.1:8080
```

With no `config/lethe.toml`, Lethe starts with a deterministic **offline mock engine**
so the UI, fusion and streaming can be exercised without network access or API keys.

To configure real engines:

```bash
cp config/lethe.example.toml config/lethe.toml
cargo run -- config/lethe.toml
```

## Configuration highlights

```toml
[server]
bind = "127.0.0.1:8080"
worker_threads = 4

[search]
deadline_ms = 4000
per_engine_timeout_ms = 2500
max_hits_per_engine = 20
breaker_threshold = 3       # consecutive failures before an engine is skipped
breaker_cooldown_secs = 60

[egress]
mode = "direct"          # "direct" | "tor" | "proxy"
socks = "127.0.0.1:9050"

[cache]
max_bytes = 33554432     # 0 disables the cache
ttl_secs = 600

[engines.duckduckgo_html]
enabled = true
kind = "html"
weight = 0.8

# Federate to a SearXNG (or another Lethe) instance's JSON API.
[engines.searxng_federation]
enabled = false
kind = "searxng"
base_url = "https://searx.example.org"
weight = 1.0
```

See [`config/lethe.example.toml`](config/lethe.example.toml) for all options.

## Endpoints

| Route | Purpose |
|---|---|
| `GET /` | Search page (works without JS) |
| `GET /search?q=…` | Server-rendered results (no-JS fallback) |
| `GET /api/search/stream?q=…` | SSE: `start`, `partial`, `engine_error`, `final`, `done` |
| `GET /proxy/media?url=…` | Opt-in, SSRF-guarded image proxy (`ui.load_remote_media`) |
| `GET /opensearch.xml` | OpenSearch descriptor so browsers can add Lethe as a search engine |
| `GET /healthz` | Status, enabled engines, cache usage, egress mode |
| `GET /static/app.{css,js}` | Embedded assets, served locally |

## Tests

```bash
cargo build
cargo test --workspace     # unit + HTTP integration tests (offline)
cargo clippy --workspace --all-targets
cargo bench -p lethe-core  # RRF fusion benchmark
./scripts/smoke.sh         # boot on a temp port, hit endpoints, print RSS
./scripts/rss-bench.sh     # release-mode RSS & 10-concurrency load harness
```

The integration test suite in `crates/lethe-web/tests/api.rs` drives the real axum
router with `tower::ServiceExt` and the mock engine, so it needs no network.

## Deployment

`deploy/lethe.service` is a hardened systemd unit (`DynamicUser`, `ProtectSystem=strict`,
`MemoryMax=256M`, address-family restriction). Build and install:

```bash
cargo build --release
sudo install -m755 target/release/lethe /usr/local/bin/lethe
sudo install -Dm644 config/lethe.example.toml /etc/lethe/lethe.toml
sudo cp deploy/lethe.service /etc/systemd/system/
sudo systemctl enable --now lethe
```

It binds to `127.0.0.1` by default. For remote access put an authenticating reverse
proxy in front rather than exposing the port.

## Privacy notes

- Queries are never persisted; the cache key is a BLAKE3 hash and holds only fused
  results in memory.
- The outbound client has no cookie store and a hard response-size cap.
- Result URLs are displayed with tracking parameters removed; links use
  `rel="noreferrer noopener"`.
- The UI sends a strict CSP, `Referrer-Policy: no-referrer`, and loads no external
  assets.
- `egress.mode = "tor"` routes upstream traffic through a local SOCKS endpoint (no
  silent fallback to direct).

## Legal / etiquette note

Many large engines' terms forbid automated querying. Lethe is designed around engines
and APIs that permit it (and/or your own Tor-mediated access), and treats each adapter
as swappable. Respect upstream rate limits and terms.

## Roadmap

M0–M6 core roadmap items are implemented: RRF orchestration, circuit breakers, global
concurrency limit, per-engine rate limiting, `lethe-adblock` (ABP/hosts filter engine
wired into DuckDuckGo HTML, search fusion, `/proxy/media`, and UI stats),
Wikipedia/Marginalia/Brave/Mojeek/Kagi JSON adapters, SSR + SSE pagination UI, Tor SOCKS5
startup probing, UI egress/circuit badges, opt-in SSRF-guarded media proxy, fusion
benchmark, memory/RSS regression harness, privacy & resilience regression suites, smoke
script, hardened systemd unit, and `SIGHUP` hot-reload of engine enable/disable +
weights (other settings require restart). Optional future work: news/image verticals
and `cargo-fuzz` targets. See §16 of the architecture document.
