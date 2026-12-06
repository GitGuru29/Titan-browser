//! Memory, RSS, and concurrent load regression harness (M5).
//!
//! Spawns the real `lethe` binary against an in-process mock upstream serving
//! SearXNG, Wikipedia, and Marginalia JSON payloads, verifies idle and
//! 10-concurrent-worker RSS ceilings (< 25 MiB idle, < 100 MiB under load),
//! checks for RSS drift across consecutive uncached waves, and exercises
//! cached latency and `/healthz` cache accounting.

use std::collections::HashMap;
use std::path::PathBuf;
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};

use axum::extract::Query as AxumQuery;
use axum::routing::get;
use axum::{Json, Router};
use serde_json::{json, Value};

const MAX_IDLE_RSS_KB: u64 = 25 * 1024;
const MAX_LOAD_RSS_KB: u64 = 100 * 1024;
const CACHE_BUDGET_BYTES: usize = 8 * 1024 * 1024;

struct ChildGuard {
    child: Child,
    config_path: PathBuf,
}

impl Drop for ChildGuard {
    fn drop(&mut self) {
        let _ = self.child.kill();
        let _ = self.child.wait();
        let _ = std::fs::remove_file(&self.config_path);
    }
}

async fn spawn_mock_upstream() -> String {
    let app = Router::new()
        .route(
            "/searx/search",
            get(|AxumQuery(params): AxumQuery<HashMap<String, String>>| async move {
                tokio::time::sleep(Duration::from_millis(5)).await;
                let q = params.get("q").cloned().unwrap_or_default();
                let results: Vec<Value> = (1..=20)
                    .map(|i| {
                        json!({
                            "url": format!("https://searx-site-{i}.example/{q}"),
                            "title": format!("SearX result {i} for {q}"),
                            "content": format!("Snippet body number {i} matching query {q} with realistic length.")
                        })
                    })
                    .collect();
                Json(json!({ "results": results }))
            }),
        )
        .route(
            "/wiki/w/api.php",
            get(|AxumQuery(params): AxumQuery<HashMap<String, String>>| async move {
                tokio::time::sleep(Duration::from_millis(4)).await;
                let q = params.get("srsearch").cloned().unwrap_or_default();
                let search: Vec<Value> = (1..=20)
                    .map(|i| {
                        json!({
                            "title": format!("Wiki Article {i} {q}"),
                            "snippet": format!("<span class=\"searchmatch\">{q}</span> encyclopedia summary {i}.")
                        })
                    })
                    .collect();
                Json(json!({ "query": { "search": search } }))
            }),
        )
        .route(
            "/marginalia/search",
            get(|AxumQuery(params): AxumQuery<HashMap<String, String>>| async move {
                tokio::time::sleep(Duration::from_millis(6)).await;
                let q = params.get("query").cloned().unwrap_or_default();
                let results: Vec<Value> = (1..=20)
                    .map(|i| {
                        json!({
                            "url": format!("https://indie-{i}.example/post/{q}"),
                            "title": format!("Marginalia post {i} about {q}"),
                            "description": format!("Small web notes #{i} discussing {q}.")
                        })
                    })
                    .collect();
                Json(json!({ "results": results }))
            }),
        );

    let listener = tokio::net::TcpListener::bind("127.0.0.1:0")
        .await
        .expect("bind mock upstream");
    let addr = listener.local_addr().unwrap();
    tokio::spawn(async move {
        axum::serve(listener, app).await.unwrap();
    });
    format!("http://{addr}")
}

fn free_loopback_port() -> u16 {
    let listener = std::net::TcpListener::bind("127.0.0.1:0").expect("bind ephemeral port");
    listener.local_addr().unwrap().port()
}

fn write_temp_config(port: u16, upstream: &str) -> PathBuf {
    let path = std::env::temp_dir().join(format!(
        "lethe-rss-harness-{}-{port}.toml",
        std::process::id()
    ));
    let toml = format!(
        r#"[server]
bind = "127.0.0.1:{port}"
worker_threads = 4

[search]
deadline_ms = 3000
per_engine_timeout_ms = 2000
max_hits_per_engine = 20
max_engines = 8
breaker_threshold = 3
breaker_cooldown_secs = 60

[cache]
max_bytes = {CACHE_BUDGET_BYTES}
ttl_secs = 600

[engines.searxng_federation]
enabled = true
kind = "searxng"
base_url = "{upstream}/searx"
weight = 1.0

[engines.wikipedia]
enabled = true
kind = "domain"
base_url = "{upstream}/wiki"
weight = 0.9

[engines.marginalia]
enabled = true
kind = "json"
base_url = "{upstream}/marginalia"
weight = 1.0
"#
    );
    std::fs::write(&path, toml).expect("write temp config");
    path
}

#[cfg(target_os = "linux")]
fn read_rss_kb(pid: u32) -> Option<u64> {
    let status = std::fs::read_to_string(format!("/proc/{pid}/status")).ok()?;
    for line in status.lines() {
        if let Some(rest) = line.strip_prefix("VmRSS:") {
            let kb = rest.split_whitespace().next()?.parse::<u64>().ok()?;
            return Some(kb);
        }
    }
    None
}

#[cfg(not(target_os = "linux"))]
fn read_rss_kb(pid: u32) -> Option<u64> {
    let output = Command::new("ps")
        .args(["-o", "rss=", "-p", &pid.to_string()])
        .output()
        .ok()?;
    if !output.status.success() {
        return None;
    }
    String::from_utf8_lossy(&output.stdout)
        .trim()
        .parse::<u64>()
        .ok()
}

async fn wait_for_ready(client: &reqwest::Client, base_url: &str) {
    let health_url = format!("{base_url}/healthz");
    for _ in 0..80 {
        if let Ok(resp) = client.get(&health_url).send().await {
            if resp.status().is_success() {
                return;
            }
        }
        tokio::time::sleep(Duration::from_millis(50)).await;
    }
    panic!("lethe server did not become ready at {health_url}");
}

async fn run_wave(
    client: &reqwest::Client,
    base_url: &str,
    pid: u32,
    concurrency: usize,
    total_requests: usize,
    prefix: &str,
    unique_queries: bool,
) -> (u64, Vec<u64>, Duration) {
    let stop_sampler = Arc::new(AtomicBool::new(false));
    let peak_rss_kb = Arc::new(AtomicU64::new(read_rss_kb(pid).unwrap_or(0)));

    let sampler_flag = stop_sampler.clone();
    let sampler_peak = peak_rss_kb.clone();
    let sampler = tokio::spawn(async move {
        while !sampler_flag.load(Ordering::Relaxed) {
            if let Some(rss) = read_rss_kb(pid) {
                sampler_peak.fetch_max(rss, Ordering::Relaxed);
            }
            tokio::time::sleep(Duration::from_millis(25)).await;
        }
    });

    let next_idx = Arc::new(AtomicU64::new(0));
    let start = Instant::now();
    let mut workers = Vec::with_capacity(concurrency);

    for _ in 0..concurrency {
        let client = client.clone();
        let base_url = base_url.to_string();
        let next_idx = next_idx.clone();
        let prefix = prefix.to_string();

        workers.push(tokio::spawn(async move {
            let mut latencies = Vec::new();
            loop {
                let idx = next_idx.fetch_add(1, Ordering::Relaxed) as usize;
                if idx >= total_requests {
                    break;
                }
                let q = if unique_queries {
                    format!("{prefix}-{idx}")
                } else {
                    format!("{prefix}-{}", idx % 10)
                };
                let is_ssr = idx.is_multiple_of(2);
                let url = if is_ssr {
                    format!("{base_url}/search?q={q}")
                } else {
                    format!("{base_url}/api/search/stream?q={q}")
                };

                let req_start = Instant::now();
                let resp = client.get(&url).send().await.expect("request failed");
                assert!(resp.status().is_success(), "bad status: {}", resp.status());
                let body = resp.text().await.expect("read body");
                if is_ssr {
                    assert!(
                        body.contains("result"),
                        "SSR response missing results for {q}"
                    );
                } else {
                    assert!(
                        body.contains("event: done"),
                        "SSE response missing done event for {q}"
                    );
                }
                latencies.push(req_start.elapsed().as_micros() as u64);
            }
            latencies
        }));
    }

    let mut all_latencies = Vec::with_capacity(total_requests);
    for w in workers {
        all_latencies.extend(w.await.expect("worker panicked"));
    }
    let elapsed = start.elapsed();

    stop_sampler.store(true, Ordering::Relaxed);
    let _ = sampler.await;
    if let Some(rss) = read_rss_kb(pid) {
        peak_rss_kb.fetch_max(rss, Ordering::Relaxed);
    }

    all_latencies.sort_unstable();
    (peak_rss_kb.load(Ordering::Relaxed), all_latencies, elapsed)
}

fn percentile_ms(sorted_us: &[u64], pct: usize) -> f64 {
    if sorted_us.is_empty() {
        return 0.0;
    }
    let idx = ((sorted_us.len() - 1) * pct) / 100;
    sorted_us[idx] as f64 / 1000.0
}

#[tokio::test]
async fn memory_rss_and_load_regression() {
    let upstream = spawn_mock_upstream().await;
    let port = free_loopback_port();
    let config_path = write_temp_config(port, &upstream);

    let bin = env!("CARGO_BIN_EXE_lethe");
    let child = Command::new(bin)
        .arg(&config_path)
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .spawn()
        .expect("spawn lethe binary");
    let pid = child.id();
    let _guard = ChildGuard { child, config_path };

    let client = reqwest::Client::builder()
        .timeout(Duration::from_secs(10))
        .build()
        .unwrap();
    let base_url = format!("http://127.0.0.1:{port}");
    wait_for_ready(&client, &base_url).await;

    let idle_rss_kb = read_rss_kb(pid).expect("read idle RSS");
    assert!(
        idle_rss_kb <= MAX_IDLE_RSS_KB,
        "idle RSS {idle_rss_kb} KB exceeded ceiling {MAX_IDLE_RSS_KB} KB"
    );

    // Wave 1: 100 uncached queries at concurrency 10.
    let (wave1_peak_kb, wave1_lat_us, wave1_elapsed) =
        run_wave(&client, &base_url, pid, 10, 100, "wave1", true).await;
    assert!(
        wave1_peak_kb <= MAX_LOAD_RSS_KB,
        "wave 1 peak RSS {wave1_peak_kb} KB exceeded ceiling {MAX_LOAD_RSS_KB} KB"
    );

    // Wave 2: another 100 uncached queries at concurrency 10 to detect RSS drift.
    let (wave2_peak_kb, wave2_lat_us, wave2_elapsed) =
        run_wave(&client, &base_url, pid, 10, 100, "wave2", true).await;
    assert!(
        wave2_peak_kb <= MAX_LOAD_RSS_KB,
        "wave 2 peak RSS {wave2_peak_kb} KB exceeded ceiling {MAX_LOAD_RSS_KB} KB"
    );
    // Cache holds at most CACHE_BUDGET_BYTES (8 MiB), so wave 2 peak should not
    // balloon beyond wave 1 peak + cache budget + 16 MiB headroom.
    let drift_ceiling_kb = wave1_peak_kb + (CACHE_BUDGET_BYTES as u64 / 1024) + 16 * 1024;
    assert!(
        wave2_peak_kb <= drift_ceiling_kb,
        "RSS drifted excessively from {wave1_peak_kb} KB to {wave2_peak_kb} KB (ceiling {drift_ceiling_kb} KB)"
    );

    // Wave 3: 100 cached requests (repeated hot set of 10 queries).
    let _ = run_wave(&client, &base_url, pid, 10, 10, "hot", false).await;
    let (cached_peak_kb, cached_lat_us, cached_elapsed) =
        run_wave(&client, &base_url, pid, 10, 100, "hot", false).await;
    assert!(
        cached_peak_kb <= MAX_LOAD_RSS_KB,
        "cached wave peak RSS {cached_peak_kb} KB exceeded ceiling {MAX_LOAD_RSS_KB} KB"
    );

    let health: Value = client
        .get(format!("{base_url}/healthz"))
        .send()
        .await
        .unwrap()
        .json()
        .await
        .unwrap();
    let cache_bytes = health["cache_bytes"].as_u64().unwrap_or(0) as usize;
    assert!(
        cache_bytes <= CACHE_BUDGET_BYTES,
        "cache_bytes {cache_bytes} exceeded budget {CACHE_BUDGET_BYTES}"
    );
    assert!(cache_bytes > 0, "expected non-zero cache usage after waves");

    let post_load_rss_kb = read_rss_kb(pid).unwrap_or(0);
    let wave1_qps = 100.0 / wave1_elapsed.as_secs_f64();
    let wave2_qps = 100.0 / wave2_elapsed.as_secs_f64();
    let cached_qps = 100.0 / cached_elapsed.as_secs_f64();

    eprintln!(
        "RSS harness summary:\n  \
         idle_rss={idle_rss_kb} KB (limit {MAX_IDLE_RSS_KB} KB)\n  \
         wave1_peak={wave1_peak_kb} KB, p50={:.2} ms, p95={:.2} ms, qps={wave1_qps:.1}\n  \
         wave2_peak={wave2_peak_kb} KB, p50={:.2} ms, p95={:.2} ms, qps={wave2_qps:.1}\n  \
         cached_peak={cached_peak_kb} KB, p50={:.2} ms, p95={:.2} ms, qps={cached_qps:.1}\n  \
         post_load_rss={post_load_rss_kb} KB, cache_bytes={cache_bytes}/{CACHE_BUDGET_BYTES}",
        percentile_ms(&wave1_lat_us, 50),
        percentile_ms(&wave1_lat_us, 95),
        percentile_ms(&wave2_lat_us, 50),
        percentile_ms(&wave2_lat_us, 95),
        percentile_ms(&cached_lat_us, 50),
        percentile_ms(&cached_lat_us, 95),
    );
}
