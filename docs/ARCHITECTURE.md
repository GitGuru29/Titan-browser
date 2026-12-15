# Lethe — Architecture & Design Document

| | |
|---|---|
| **Status** | Draft v0.1 (design) |
| **Target** | Linux, self-hosted, single user or small trusted group |
| **Language** | Rust (edition 2021, stable) |
| **Interface** | Localhost web UI + small JSON/SSE API |
| **Codename** | Lethe (placeholder) |

---

## 1. Summary

Lethe is a **stateless metasearch engine**. A query is normalized, then fanned out in
parallel to a configurable set of upstream engines and APIs. Each adapter returns a
small, bounded list of raw hits. Results are deduplicated, fused with Reciprocal Rank
Fusion (RRF), and **streamed incrementally** to a local browser UI over Server-Sent
Events (SSE). There is no web crawl, no inverted index, and no query history.

Three properties drive every design decision:

1. **Privacy** — the upstream engines should learn as little as possible, and the
   instance should retain nothing about the user.
2. **Speed** — parallel fan-out, hard per-engine deadlines, and progressive rendering;
   slow engines must not block fast ones.
3. **Low RAM** — the corpus lives upstream, so memory is dominated by in-flight HTTP
   responses, connection pools, and a bounded cache. Everything is sized in bytes, not
   "number of items", and every queue is bounded.

---

## 2. Goals and non-goals

### Goals

- **Privacy by default**: no query logging, no cookies sent upstream, no third-party
  page assets, tracker parameters stripped from result URLs, `Referrer-Policy:
  no-referrer`, strict CSP. Optional Tor/proxy egress so upstream engines see the Tor
  exit (or a proxy) rather than the server IP.
- **Fast**: p50 first result < 700 ms; p95 full result set < 2.5 s on a normal home
  connection; graceful degradation when engines are slow.
- **Lean**: < 25 MB idle RSS, < 100 MB under 10 concurrent queries, configurable cache
  byte budget (default 32 MB).
- **Operable**: single static binary, one TOML file, systemd unit, binds to
  `127.0.0.1` by default.
- **Extensible**: adding an engine = implementing one trait; no core changes.
- **Honest fusion**: deterministic, explainable ranking and dedup.

### Non-goals

- Crawling or indexing the web. (Not a crawler, not a search index.)
- Matching Google/Bing relevance quality. We fuse; we do not out-rank them.
- Public, multi-tenant hosting with per-user accounts and quotas.
- Evading captchas/anti-bot systems, or scaling past upstream terms of service.
- Serving as an open web proxy (see §10, SSRF/proxy risks).

---

## 3. Privacy & threat model

### 3.1 Assets

- **Q** — the user's query text.
- **IP_u** — the user's IP (only ever seen by the Lethe server, which is local).
- **IP_s** — the server's egress IP (seen by upstream engines unless Tor/proxy is used).
- **P** — the user's inferred interests (derived from query patterns over time).

### 3.2 Adversaries

| Adversary | What they can see | Mitigation |
|---|---|---|
| Upstream search engine | Query text, `IP_s`, TLS metadata, request timing | Tor/proxy egress, no cookies, generic headers, no per-user identifiers |
| Network observer (ISP) | TLS to upstreams (SNI/IP); TLS to localhost is loopback | ECH where available; Tor hides destination |
| Other instance users | Shared result cache, timing | Cache keyed per-instance; optional cache disable; no per-user accounts |
| Host operator's logs / disk | Anything persisted | Nothing about queries persisted; error-only tracing with redaction |
| Third-party page assets | `IP_u` when the browser loads them | No external assets on the UI; strip trackers from result links; no auto-loading remote images |
| The browser itself | History, autofill | Nothing we can control; we add `no-referrer`, `rel="noreferrer noopener"` |

### 3.3 Privacy rules (checklist, enforced in code review)

- [ ] **No query persistence.** Queries are never written to disk. The in-memory cache
      key is a hash; the plaintext query is dropped after the response.
- [ ] **Logging redaction.** `tracing` is configured at `warn`/`error`. Any record that
      could contain a query or URL must pass through a redactor. A `--debug-privacy`
      flag (off by default) is required to see query text.
- [ ] **No cookies upstream.** The HTTP client has no cookie store. `Cookie` headers
      from adapters are stripped.
- [ ] **Generic request headers.** Fixed, plausible `User-Agent` per engine profile;
      no `X-Forwarded-For`, no `Via`, no identifying headers. Trim header set to the
      minimum the engine needs.
- [ ] **No client identifiers.** No analytics, no fonts/CDNs, no third-party JS. All UI
      assets are embedded in the binary and served from localhost.
- [ ] **Strict response headers** on the UI: `Content-Security-Policy` (no
      `unsafe-inline` where avoidable), `Referrer-Policy: no-referrer`,
      `X-Content-Type-Options: nosniff`, `Permissions-Policy` deny-all,
      `Cross-Origin-Opener-Policy: same-origin`.
- [ ] **Tracker stripping.** Remove known tracking params (`utm_*`, `fbclid`, `gclid`,
      `mc_eid`, `igshid`, …) from result URLs at display time, behind a curated
      allow/deny list, without breaking the link.
- [ ] **Outbound links** use `rel="noreferrer noopener"` and open in a new tab.
- [ ] **No auto-loaded remote content.** Result thumbnails/favicons are *not* fetched by
      the browser by default (that would leak `IP_u` to arbitrary sites). Optional
      server-side proxy is opt-in and SSRF-guarded (§10).
- [ ] **Cache hygiene.** Shared cache is a cross-query side channel. Default: keep it
      small, in-memory, and per-instance; document how to disable it for single-user
      maximum privacy.
- [ ] **Egress mode is explicit.** `egress = "direct" | "tor" | "proxy"`. `tor` refuses
      to start if the SOCKS endpoint is unreachable (no silent fallback to direct).

### 3.4 Residual risks (be honest)

- **Query correlation without Tor.** If egress is direct, an upstream engine can link
  all queries to `IP_s` and thus to each other. Tor/proxy is the only real fix; note it
  in the UI when `egress = "direct"`.
- **Timing side channels.** Cache hits return faster than misses. Low severity for a
  single-user instance; can be padded if it ever matters.
- **Tor is not magic.** Exit nodes are public; some engines block Tor; end-to-end
  correlation by a global adversary is out of scope.
- **Malicious result content.** We render titles/snippets as text (escaped), never HTML.

---

## 4. High-level architecture

```
                         ┌─────────────────────────────────────────────┐
   browser (localhost)   │                  Lethe server                │
  ┌───────────────┐      │                                             │
  │  SSR page +   │ HTTP │  ┌──────────┐   ┌──────────────┐            │
  │  tiny JS      │◀────▶│  │  web     │──▶│ orchestrator │            │
  │  (SSE client) │ SSE  │  │ (axum)   │   │  (fan-out)   │            │
  └───────────────┘      │  └────┬─────┘   └──────┬───────┘            │
                         │       │                │ spawn N             │
                         │       │           ┌────▼─────────────────┐   │
                         │       │           │ engine adapters      │   │
                         │       │           │ (trait objects)      │   │
                         │       │           └────┬─────────────────┘   │
                         │       │                │ shared HTTP client  │
                         │  ┌────▼─────┐   ┌──────▼───────┐            │
                         │  │  cache   │   │ http + egress│───────────▶ upstreams
                         │  │ (LRU, B) │   │  (rustls,    │   (direct / Tor / proxy)
                         │  └──────────┘   │   no cookies)│            │
                         │                 └──────────────┘            │
                         │  ┌──────────────────────────────────────┐   │
                         │  │ aggregator: normalize → dedup → RRF   │   │
                         │  └──────────────────────────────────────┘   │
                         └─────────────────────────────────────────────┘
```

**Flow in one line:** `web → parse/normalize query → cache lookup → (miss) fan-out
adapters → collect bounded hits → normalize URLs → dedup → RRF → stream to UI`.

There is no database and no index. The only persistent state is configuration.

---

## 5. Query lifecycle

1. **Ingress** — `GET /search?q=…&engines=…&page=…` (or `POST /api/search`).
   Validate length (≤ 512 chars), strip control chars, reject empty.
2. **Normalize** — Unicode NFKC, collapse whitespace, lowercase for cache key only
   (never for the query sent upstream — case/operators can matter).
3. **Cache probe** — key = `BLAKE3(version ‖ normalized_query ‖ engine_set ‖ page)`.
   On hit: stream cached fused results immediately, mark `cached`.
4. **Plan** — select engines (default set or user override), assign weights, compute a
   global deadline (`now + deadline_ms`) and a per-engine timeout.
5. **Fan-out** — spawn one task per engine, gated by a global `Semaphore` (limit upstream
   concurrency). Each task: build request → send via shared client → enforce body cap →
   parse (streaming) → emit `EngineBatch{engine, hits}` or `EngineError`.
6. **Stream partials** — every `EngineBatch` is forwarded to the UI over SSE as it
   arrives, so the user sees results before all engines finish.
7. **Fuse** — once the deadline passes or all engines finish, run normalize → dedup →
   RRF over the accumulated bounded hit set.
8. **Emit final** — send the fused, ranked list as the `final` SSE event (and store it
   in the cache keyed in step 3).
9. **Cancel stragglers** — any engine still running is cancelled via a
   `CancellationToken` when the deadline fires; its partial output is discarded.
10. **Drop** — all per-query allocations (arena) are freed when the response task ends.

### Sequence (success path)

```
browser        web           orchestrator       adapters(xN)        upstream
  │  GET /search │                │                  │                 │
  │─────────────▶│                │                  │                 │
  │              │ cache miss     │                  │                 │
  │              │───────────────▶│  spawn N         │                 │
  │              │                │─────────────────▶│  GET …          │
  │              │                │                  │────────────────▶│
  │              │  SSE: start    │                  │                 │
  │◀─────────────│                │                  │                 │
  │              │                │   EngineBatch#1  │                 │
  │◀── SSE: partial ──────────────│◀─────────────────│◀────────────────│
  │              │                │   EngineBatch#2  │                 │
  │◀── SSE: partial ──────────────│◀─────────────────│◀────────────────│
  │              │                │  fuse (RRF)      │                 │
  │◀── SSE: final ────────────────│                  │                 │
  │              │                │  cancel stragglers                 │
```

---

## 6. Component design

### 6.1 HTTP client & egress (`http`)

- **One shared `reqwest::Client`** per egress profile, built on `hyper` + `rustls`.
  TLS session resumption and HTTP/2 multiplexing reduce per-query latency.
- **Connection pool** bounded (`pool_max_idle_per_host = 8`, global idle cap) so RAM is
  predictable.
- **Body cap**: wrap the response stream and abort past `max_body_bytes` (default
  1.5 MB/engine). Prevents a hostile/huge response from spiking RSS.
- **Timeouts**: connect timeout 2 s, per-engine total timeout 2.5–4 s, per-read idle
  timeout. All configurable.
- **No cookie store**, no redirect auto-follow past a small cap (engines may redirect to
  a consent/captcha page — treat that as an error, not content).
- **DNS**: `hickory-resolver` with a bounded cache; optional DoH. Pre-resolve common
  engine hosts at startup to warm the cache.
- **Egress profiles**:
  - `direct` — default; upstreams see `IP_s`.
  - `tor` — route through a SOCKS5 endpoint (`127.0.0.1:9050`). Startup health-check;
    **no silent fallback**.
  - `proxy` — generic SOCKS/HTTP proxy.
- **Compression**: advertise `gzip`/`br`; decompress with a size cap (zip-bomb guard).

### 6.2 Engine adapter framework (`engines`)

Adding an engine is one file implementing a trait.

```rust
#[async_trait::async_trait]
pub trait Engine: Send + Sync {
    /// Stable id used in config, cache keys and telemetry.
    fn id(&self) -> &'static str;

    /// Fusion weight (default 1.0). Higher = more trust in this engine.
    fn weight(&self) -> f32 { 1.0 }

    /// Declares what the orchestrator must know without calling it.
    fn capabilities(&self) -> Capabilities {
        Capabilities::default() // paging, suggestions, news, safe-search, etc.
    }

    /// Perform one query. Implementations MUST be cancellation-safe and
    /// MUST NOT exceed `ctx.max_hits`.
    async fn search(&self, ctx: &SearchCtx, q: &Query)
        -> Result<Vec<RawHit>, EngineError>;
}
```

**Adapter responsibilities**

- Build the upstream request (URL/params/headers profile for that engine).
- Enforce its own result cap (`ctx.max_hits`, e.g. 20).
- Parse with a **streaming** parser (§8), emitting only the fields we keep.
- Map engine-specific result shapes to `RawHit`.
- Classify failures: `Timeout`, `Blocked` (captcha/403), `Parse`, `Http(status)`,
  `RateLimited(retry_after)`. Never panic on malformed input.

**Engine categories** (all implemented via the same trait):

| Category | Examples | Notes |
|---|---|---|
| HTML scraping | DuckDuckGo HTML, Mojeek, Marginalia | Fragile; isolate parsing, expect breakage |
| JSON API | Brave, Mojeek API, Marginalia API, Kagi (paid) | Preferred: stable, allowed |
| Domain APIs | Wikipedia, Stack Exchange | Good for verticals; explicit, cheap |
| Federation | another SearXNG / Lethe instance (`format=json`) | Powerful: aggregate across instances |
| Meta | Openverse (media), GitHub (if desired) | Opt-in verticals |

> **Design stance:** prefer official APIs; treat HTML scraping as best-effort and
> clearly labelled. A broken scraper must degrade to "engine unavailable", never to a
> wrong page of results.

**Robustness**

- **Circuit breaker** per engine: after N consecutive failures, open the circuit for
  `cooldown` (e.g., 60 s) and skip it (reported to the UI as "unavailable").
- **Rate limiting**: token bucket per engine (`governor`) to stay polite.
- **Response fingerprint check**: if the body looks like a captcha/consent page, return
  `Blocked` and trip the breaker.

### 6.3 Orchestrator (`core`)

- Uses `tokio::task::JoinSet` (or `FuturesUnordered`) to run adapters concurrently.
- **Global semaphore** caps concurrent upstream requests (default 64) → bounded RAM and
  polite behavior.
- **Deadline-driven**: one `tokio::time::sleep` at the global deadline; whichever fires
  first (all-done vs deadline) ends collection. A `CancellationToken` cancels the rest.
- **Deterministic output**: even with racing tasks, results are fused by stable keys so
  identical inputs produce identical ordering (important for tests).
- **Backpressure**: the SSE channel is bounded; if the browser is slow, we batch/drop
  intermediate partials rather than buffer unboundedly.

### 6.4 Aggregation, dedup & ranking (`core::rank`)

**Step 1 — Normalize URLs** (for dedup key only; display URL is preserved, minus
tracking params):

- lowercase scheme + host; strip default ports; drop fragment.
- remove tracking params from a curated list; keep the rest.
- optional `www.` fold (config).
- canonicalize percent-encoding.

**Step 2 — Exact dedup** by normalized URL (keep the hit with the best incoming rank,
merge engine provenance and the longest snippet).

**Step 3 — Near-dup suppression** (optional) via SimHash/MinHash of
`title + snippet`; merge above a similarity threshold. Bounded and O(n) with n ≤ ~200.

**Step 4 — Reciprocal Rank Fusion**:

```
score(hit) = Σ_over_engines  weight_e · 1 / (k + rank_e(hit))
```

- `k = 60` (standard RRF constant), `rank_e` is 1-based within each engine's list.
- Hits only from low-weight engines still surface if they appear high.
- Optional boosts (config-gated): exact title match, domain diversity penalty (avoid 5
  results from one host), recency if the engine supplies a date.
- **Tie-breakers** (deterministic): score desc → best single rank asc → engine id →
  normalized URL.

**Step 5 — Diversity**: cap results per host (e.g., max 3) in the top-N window so one
site cannot dominate.

Complexity: sorting n ≤ 200 items is negligible; fusion is effectively free compared to
network time.

### 6.5 Cache (`cache`)

- **In-memory only**, sharded LRU with a **byte budget** (`quick_cache` weights, or a
  small hand-rolled sharded LRU). Default 32 MB, `0` disables.
- Key: `BLAKE3(cache_version ‖ normalized_query ‖ sorted(engine_ids) ‖ page)`.
- Value: the *fused* result list (compact, interned strings) + timestamp.
- TTL default 10 min (search results decay fast). `stale-while-revalidate` optional.
- **No persistence.** Process exit clears everything.
- **Privacy note:** a shared cache is a cross-query side channel; document `cache = 0`
  for maximum privacy, and never cache when a "private/incognito" flag is set.

### 6.6 Web / UI (`web`)

- **`axum`** server bound to `127.0.0.1:8080` by default.
- **Server-rendered HTML** with **`maud`** (compile-time templates, no runtime template
  engine, no template-injection risk). Minimal vanilla JS handles SSE and progressive
  insertion; no framework, no build step.
- **SSE endpoint** `GET /api/search/stream?q=…` emits:
  - `start` — query echo (escaped), engine plan, cache status.
  - `partial` — `{engine, hits[]}` as each adapter finishes.
  - `final` — fused ranked list + timing summary.
  - `done` — closes the stream.
  - `error` — a human-readable message (never a stack trace).
- **Progressive UX**: partial results render immediately (grouped by arrival), then the
  `final` event re-orders them into the fused ranking.
- **Accessibility & no-JS fallback**: `GET /search` renders a full non-streaming result
  page server-side, so the engine works with JS disabled.
- **Assets** (CSS, tiny JS, favicon) are `include_bytes!`-embedded and served locally.

### 6.7 Config (`config`)

- Single TOML file, `serde`-deserialized, validated at startup with clear errors.
- Hot-reload (SIGHUP) — reloads engine enable/disable and weights from config without a
  restart (process-level settings like bind/egress/cache sizing still require restart);
  never reload on every request.
- See `config/lethe.example.toml`.

---

## 7. Data model (Rust sketch)

```rust
pub struct Query {
    pub raw: Box<str>,          // sent upstream (case preserved)
    pub normalized: Box<str>,   // NFKC + collapsed ws, for cache/dedup keys
    pub engine_ids: Vec<EngineId>,
    pub page: u8,
    pub safe_search: SafeSearch,
}

pub struct SearchCtx {
    pub deadline: Instant,
    pub max_hits: usize,        // per engine, e.g. 20
    pub client: Arc<HttpClient>,
    pub cancel: CancellationToken,
    pub rate: Arc<RateLimiters>,
}

pub struct RawHit {
    pub url: Box<str>,          // absolute, as returned (pre-normalization)
    pub title: Box<str>,
    pub snippet: Box<str>,
    pub rank: u16,              // 1-based position within its engine
    pub engine: EngineId,
    pub published: Option<CompactString>,
    pub thumbnail: Option<Box<str>>, // never auto-loaded; opt-in proxy only
}

pub struct FusedHit {
    pub url: Box<str>,
    pub display_url: Box<str>,  // tracker params stripped
    pub title: Box<str>,
    pub snippet: Box<str>,
    pub score: f32,
    pub sources: SmallVec<[(EngineId, u16); 4]>, // provenance + per-engine rank
}

pub enum EngineError {
    Timeout,
    Blocked,                    // captcha / consent / 403
    RateLimited { retry_after: Option<Duration> },
    Http(u16),
    Parse,
    Cancelled,
}
```

**Memory notes:** prefer `Box<str>`/`CompactString`/`Arc<str>` over `String` growth;
`SmallVec` for the tiny provenance list; keep hit count bounded so the whole set fits in
one modest arena.

---

## 8. Low-memory design

The target is **< 25 MB idle, < 100 MB under load**. Because there is no index, this is
achievable by bounding everything and streaming.

| Technique | Why it matters |
|---|---|
| **Stateless / no index** | No multi-GB mmap index; RAM is O(in-flight work), not O(corpus). |
| **Bounded fan-out** | Global semaphore caps concurrent requests; no unbounded task growth. |
| **Bounded per-engine hits** | `max_hits` (20) × engines (≤ 10) = ≤ 200 hits/query. |
| **Streaming parsers** | `lol_html` (streaming HTML), `tl`/`quick-xml` for markup, `serde_json` streaming — never build a full DOM. |
| **Body cap + abort** | Abort response streams past 1.5 MB; guards against huge/hostile bodies. |
| **Connection pool limits** | Fixed idle connections bound socket buffers. |
| **Byte-budgeted cache** | Cache cost is a configured *byte* cap, not an item count. |
| **Per-request arena** | `bumpalo` arena for short-lived hits; freed in one shot at end of request. |
| **String discipline** | `Box<str>` (exact-fit), `CompactString` (inline ≤ 24 B), `Arc<str>` interning for repeated engine ids/domains; avoid `clone()` of large strings. |
| **Bounded channels** | SSE and logs use bounded channels with drop-oldest for partials. |
| **No blocking work on tokio workers** | Parsing is CPU-light; if needed, offload to a small blocking pool, never to async threads. |
| **Allocator** | Optional `mimalloc` to reduce fragmentation/RSS drift under churn. |
| **Fixed worker count** | `worker_threads = min(cores, 4)`; metasearch is IO-bound, not CPU-bound. |

**Estimated idle RSS:** tokio runtime + axum + rustls + empty cache ≈ **10–18 MB**.
**Per active query:** ~0.5–2 MB depending on body sizes. With 10 concurrent queries and
a 32 MB cache, expect **60–90 MB** total. All figures are targets to validate with §14.

---

## 9. Performance design

| Technique | Effect |
|---|---|
| **Parallel fan-out** | Total latency ≈ slowest engine, not sum. |
| **Progressive SSE streaming** | First paint shows fast engines immediately; perceived latency drops sharply. |
| **Per-engine deadlines + cancellation** | One slow engine can't stall the page. |
| **Connection pooling + HTTP/2 + TLS resumption** | Cuts handshake cost on repeat queries. |
| **DNS cache + startup warmup** | Removes DNS from the hot path. |
| **Compression** | Less bandwidth (tradeoff: CPU); enable `gzip`/`br` with size caps. |
| **Small result caps** | Parsing and fusion stay O(hundreds of items). |
| **Cache** | Repeat/related queries answered in ~1 ms. |
| **Zero-copy parsing** | `tl`/`lol_html` avoid intermediate DOM allocations. |

**Targets (home connection, direct egress, 5 engines):**

| Metric | Target |
|---|---|
| First results visible (p50 / p95) | 600 ms / 1.5 s |
| Full fused set (p50 / p95) | 1.2 s / 2.5 s |
| Cached query | < 5 ms |
| Throughput (localhost) | ≥ 100 queries/s with cache, ≥ 30/s uncached |
| Idle RSS | < 25 MB |
| RSS @ 10 concurrent | < 100 MB |

### WebSocket vs SSE

SSE is chosen over WebSocket: one-way server→client is all we need, it works over plain
HTTP, auto-reconnects, and needs a tiny client shim. WebSocket would add upgrade
complexity and (with some proxies) more state.

---

## 10. Security

- **Bind to loopback by default.** Exposing Lethe publicly turns it into an anonymizing
  proxy and invites abuse; require an explicit `bind = "0.0.0.0"` + auth (out of scope
  for v1) to do so.
- **SSRF**: adapters only hit configured engine hosts. If an optional media proxy is
  enabled, enforce an allowlist, resolve-then-pin the IP (defeat DNS rebinding), block
  private/link-local ranges, and cap response size/type.
- **XSS**: all titles/snippets are rendered as escaped text; CSP with no third-party
  origins; no `innerHTML` with untrusted data.
- **Open redirect**: result links are external by design, but the local `/redirect`
  (if used) must validate `http(s)` and never proxy to internal ranges.
- **Dependency hygiene**: `cargo-deny` (licenses/advisories), `cargo-audit` in CI,
  minimal dependency tree, `rustls` over OpenSSL.
- **DoS**: request size/rate limits at ingress, bounded fan-out, body caps, per-engine
  circuit breakers.
- **Secrets**: API keys (Brave/Kagi) come from env/`secrecy`, never logged, never sent
  to the browser.

---

## 11. Observability (privacy-preserving)

- **Aggregate metrics only** (Prometheus optional): queries/s, cache hit ratio, per-engine
  latency histogram, per-engine error counts, circuit-breaker state, RSS. **No query
  text, no result URLs, no user identifiers.**
- **Structured logs** at `warn`/`error`, with a redaction layer that maps any
  query/URL-bearing field to `[redacted]` unless `--debug-privacy` is set.
- **Health endpoint** `GET /healthz`: process up, egress reachable (without a real
  query), breaker states.
- **Timing summary** shown in the UI per search (engine-by-engine), which doubles as a
  debugging aid for users.

---

## 12. Workspace layout & crates

```
lethe/
├── Cargo.toml                # [workspace]
├── crates/
│   ├── lethe-adblock/        # EasyList/ABP & hosts-file ad/tracker filter engine
│   ├── lethe-core/           # Query, RawHit, FusedHit, orchestrator, RRF, breakers, rate limiter
│   ├── lethe-engines/        # Engine trait + adapters (mock, DDG HTML, SearXNG, Wikipedia, Marginalia, Brave, Mojeek, Kagi)
│   ├── lethe-http/           # shared reqwest client, egress, Tor SOCKS5 probe, body cap
│   ├── lethe-cache/          # byte-budgeted LRU with TTL
│   ├── lethe-config/         # serde + toml, validation, SIGHUP reload support
│   ├── lethe-privacy/        # URL sanitizer, tracker stripping, safe hrefs
│   └── lethe-web/            # axum routes, maud templates, SSE, media proxy, embedded assets
├── src/main.rs               # binary: config → probes → adblock → engines → serve + SIGHUP
├── tests/                    # workspace RSS & load regression harness + golden fixtures
├── scripts/                  # smoke.sh & rss-bench.sh
├── deploy/                   # hardened systemd unit (lethe.service)
├── config/lethe.example.toml
└── docs/ARCHITECTURE.md
```

**Key dependencies (candidates):**

| Concern | Crate | Notes |
|---|---|---|
| Async runtime | `tokio` | `rt-multi-thread`, `macros`, `signal` |
| Web | `axum` + `tower`/`tower-http` | SSE via `axum::response::Sse` |
| HTTP client | `reqwest` (`rustls`, `socks`, `brotli`, `gzip`) | one shared client |
| TLS | `rustls` | no OpenSSL |
| HTML (streaming) | `lol_html`, `tl` | avoid `scraper` DOM in hot path |
| JSON | `serde_json` / `simd-json` | streaming where possible |
| XML/RSS | `quick-xml` | for feeds/domain APIs |
| Templates | `maud` | compile-time, escaped |
| URL | `url` | parsing + normalization |
| Hashing | `blake3`, `ahash`/`rustc-hash` | cache keys, dedup, maps |
| Strings | `compact_str`, `smallvec` | memory discipline |
| Cache | `quick_cache` | byte weights, sharded |
| Rate limit | `governor` | per-engine token buckets |
| DNS | `hickory-resolver` | bounded cache, DoH |
| Cancellation | `tokio-util` | `CancellationToken` |
| Config | `serde`, `toml` | + validation |
| Observability | `tracing`, `metrics` | redacted, aggregate |
| Allocator (opt) | `mimalloc` | lower fragmentation |
| CI | `cargo-deny`, `cargo-audit` | supply chain |

---

## 13. Configuration (example)

See `config/lethe.example.toml` for the annotated file. Shape:

```toml
[server]
bind = "127.0.0.1:8080"
worker_threads = 4

[search]
deadline_ms = 4000
per_engine_timeout_ms = 2500
max_hits_per_engine = 20
max_engines = 8
safe_search = "moderate"

[egress]
mode = "direct"          # "direct" | "tor" | "proxy"
socks = "127.0.0.1:9050" # used when mode = tor/proxy

[cache]
max_bytes = 33_554_432   # 32 MiB; 0 disables
ttl_secs = 600

[privacy]
strip_trackers = true
send_referrer = false
debug_log_queries = false

[engines.mojeek]
enabled = true
weight = 1.0

[engines.brave]
enabled = false
weight = 1.2
api_key_env = "LETHE_BRAVE_KEY"
```

---

## 14. Testing & benchmarking

- **Unit**: URL normalization, tracker stripping, RRF math, dedup, config validation.
- **Golden fixtures**: recorded upstream responses (HTML/JSON) per adapter → assert
  parsed `RawHit`s. Adapters fail loudly on fixture drift so breakage is caught in CI.
- **Fuzz**: parsers and URL sanitizer (`cargo-fuzz`) — malformed input must never panic.
- **Integration**: spin a mock upstream (wiremock/`axum`) with injected latency/failures;
  assert deadline behavior, cancellation, partial streaming, circuit breaker.
- **Latency**: `criterion` for fusion/dedup/parse microbenchmarks.
- **Memory**: scripted load (e.g., `oha`/`drill`) against a mock upstream; record RSS via
  `/proc/self/status` (`VmRSS`) and assert ceilings (< 25 MB idle, < 100 MB @ 10
  concurrent) in CI where feasible.
- **Privacy regression tests**: assert no query text appears in logs/cache files at
  default settings; assert no cookies are sent; assert tracker params removed.

---

## 15. Deployment

- **Static-ish binary**: `cargo build --release` (musl target for a fully static binary
  if desired). `lto = "thin"`, `codegen-units = 1`, `panic = "abort"` (or unwind if we
  want graceful adapter panics — prefer `catch_unwind` per engine).
- **systemd unit** (hardened): `DynamicUser=yes`, `ProtectSystem=strict`,
  `ProtectHome=yes`, `PrivateTmp=yes`, `NoNewPrivileges=yes`, `RestrictAddressFamilies`,
  `MemoryMax=256M` as a safety net, `BindReadOnlyPaths=` for the config.
- **Tor mode**: run `tor` locally (or `arti`), point `egress.socks` at it; Lethe
  refuses to start if the SOCKS probe fails.
- **Reverse proxy** only if the operator insists on remote access — then add auth,
  rate limits, and TLS, and understand the abuse implications.

---

## 16. Roadmap

| Milestone | Scope | Exit criteria | Status |
|---|---|---|---|
| **M0 — Skeleton** | workspace, config, axum hello, health endpoint | runs, < 15 MB idle | Done |
| **M1 — One engine, end-to-end** | DuckDuckGo HTML + mock adapter + SSE + basic UI | query returns results in browser | Done |
| **M2 — Fusion** | multi-engine fan-out, URL normalize, exact dedup, RRF, deadlines | deterministic fused output; tests | Done |
| **M3 — Privacy hardening** | tracker stripping, headers/CSP, redaction, no-cookie client, Tor egress | privacy regression tests pass | Done |
| **M4 — Resilience** | circuit breakers, rate limits, body caps, circuit UI | slow/broken engine degrades cleanly | Done |
| **M5 — Perf & memory** | bench harness, cache, RSS regression suite | meet §9 targets | Done |
| **M6 — Polish** | JSON adapters, pagination, opt-in media proxy, adblock, SIGHUP reload, docs | shippable self-hosted release | Done |

---

## 17. Alternatives considered

| Option | Pros | Cons vs. Lethe |
|---|---|---|
| **Just run SearXNG** | Mature, many engines, Python | Higher RAM (~200 MB+), Python runtime, we want Rust + tight memory + our privacy model. *But:* SearXNG is a great reference and can be **federated** as an adapter. |
| **Crawler + index (Tantivy)** | Full control, offline search | Wrong problem: huge disk/RAM, staleness, and no privacy advantage for web search. |
| **Proxy to a single API (Brave/Kagi)** | Simple, stable, allowed | Single point of failure/trust; no fusion; not self-contained. Good *as one adapter*. |
| **MetaGer / Whoogle** | Existing privacy front-ends | Different tradeoffs; Whoogle is single-engine (Google) proxy; MetaGer is a service, not self-hosted-first in Rust. |

**Recommendation:** build Lethe, but implement a **SearXNG federation adapter** early —
it instantly multiplies engine coverage and lets you compare fusion quality against a
battle-tested system.

---

## 18. Open questions

1. **Egress default**: direct for simplicity vs. Tor for privacy? Proposal: `direct`
   default with a prominent UI badge, `tor` recommended in docs.
2. **Cache default**: 32 MB (snappier) vs. `0` (max privacy)? Proposal: 32 MB, with a
   visible "cached" marker and a one-line way to disable.
3. **Scraping vs. APIs only**: how many best-effort scrapers to ship given fragility and
   ToS? Proposal: ship 2–3 stable ones + federation, keep the rest API-based.
4. **Safe-search** semantics differ per engine — normalize to `off|moderate|strict`.
5. **Result diversity** parameters (per-host cap, recency boost) need tuning with real
   queries.
6. **Auth** for the (out-of-scope) remote-access case — leave to a reverse proxy; do not
   build multi-tenant.

---

## 19. Glossary

- **Metasearch** — aggregate results from other search engines; no own index.
- **RRF** — Reciprocal Rank Fusion: `Σ 1/(k + rank)` across result lists.
- **SSE** — Server-Sent Events: one-way server→browser streaming over HTTP.
- **Egress** — how Lethe's outbound requests reach upstreams (direct / Tor / proxy).
- **Circuit breaker** — stop calling a failing engine for a cooldown period.
