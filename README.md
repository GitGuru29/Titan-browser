# Lethe

A self-hosted, privacy-first **metasearch** engine for Linux. It does not crawl or
index the web — it fans a query out to several upstream engines in parallel, strips
tracking, fuses the results, and streams them to a small local web UI.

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
| `lethe-cache` | byte-budgeted in-memory LRU with TTL |
| `lethe-http` | shared `reqwest`/rustls client, no cookies, hard body cap, proxy egress |
| `lethe-core` | domain types, `Engine` trait, orchestrator (deadline + cancellation, global concurrency limit), circuit breakers, RRF fusion |
| `lethe-engines` | offline `mock`, best-effort DuckDuckGo HTML, and SearXNG federation adapters |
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
| `GET /healthz` | Status, enabled engines, cache usage, egress mode |
| `GET /static/app.{css,js}` | Embedded assets, served locally |

## Tests

```bash
cargo build
cargo test --workspace
```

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

M0/M1 plus circuit breakers, a global concurrency limit, and SearXNG federation are
done. Next per the design doc: per-engine token-bucket rate limiting, more JSON API
adapters, a benchmark/memory harness, and the opt-in media proxy. See §16 of the
architecture document.
