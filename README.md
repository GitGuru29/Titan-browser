# Lethe

A self-hosted, privacy-first **metasearch** engine for Linux. It does not crawl or
index the web — it fans a query out to several upstream engines in parallel, strips
tracking, fuses the results, and streams them to a small local web UI.

- **Private by default** — no query logs, no cookies, no third-party assets, no
  client-side tracking, optional Tor egress.
- **Fast** — parallel fan-out, per-engine timeouts, and progressive streaming to the
  browser (first results usually well under a second).
- **Low RAM** — stateless design (no inverted index on disk); target < 25 MB idle and
  < 100 MB under load.
- **One binary + one TOML** — easy to deploy under systemd on localhost.

> Codename only. Rename the crates/binary once the feature set settles.

## Status

Design phase. Start with the architecture document:

- [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) — goals, privacy/threat model,
  request lifecycle, engine adapters, fusion/ranking, memory & performance budgets,
  crate layout, API, config, roadmap.
- [`config/lethe.example.toml`](config/lethe.example.toml) — annotated example config.

## Why a metasearch engine and not a crawler

A crawler needs a multi-terabyte index and gigabytes of RAM. A metasearch engine is a
**stateless aggregation proxy**: the "index" lives at the upstream engines, so our RAM
budget is set by concurrency and caches, not by corpus size. That is what makes the
low-RAM goal achievable without exotic tricks.

## Legal / etiquette note

Many large engines' terms forbid automated querying. Lethe is designed around engines
and APIs that permit it (and/or your own Tor-mediated access), and treats each adapter
as swappable. Respect upstream rate limits and terms; this project does not aim to
help anyone evade them at scale.
