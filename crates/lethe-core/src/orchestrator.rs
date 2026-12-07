//! Query orchestration: bounded parallel fan-out, deadlines, cancellation and
//! incremental event streaming.

use std::collections::HashMap;
use std::sync::Arc;
use std::time::Instant as StdInstant;

use serde::{Deserialize, Serialize};
use tokio::sync::mpsc;
use tokio::task::JoinSet;

use crate::rank;
use crate::types::{Engine, EngineError, FusedHit, Query, RawHit, SearchCtx};

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct EngineStat {
    pub engine: String,
    pub ok: bool,
    pub hits: usize,
    pub elapsed_ms: u64,
    pub error: Option<String>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct SearchOutcome {
    pub hits: Vec<FusedHit>,
    pub stats: Vec<EngineStat>,
    pub elapsed_ms: u64,
    #[serde(default)]
    pub cached: bool,
    #[serde(default)]
    pub ads_blocked: usize,
}

/// Events emitted while a search runs. Serialized straight to SSE by the web
/// layer; the `type` tag tells the browser which listener fired.
#[derive(Debug, Clone, Serialize)]
#[serde(tag = "type", rename_all = "snake_case")]
pub enum SearchEvent {
    Start {
        query: String,
        engines: Vec<String>,
        cached: bool,
    },
    Partial {
        engine: String,
        hits: Vec<RawHit>,
        elapsed_ms: u64,
    },
    EngineError {
        engine: String,
        message: String,
    },
    Final {
        outcome: SearchOutcome,
    },
}

/// Run a search over `engines`, streaming events into `tx`, and return the
/// fused outcome.
pub async fn execute(
    engines: Vec<Arc<dyn Engine>>,
    ctx: SearchCtx,
    query: Query,
    tx: mpsc::Sender<SearchEvent>,
) -> SearchOutcome {
    let started = StdInstant::now();
    let weights: HashMap<String, f32> = engines
        .iter()
        .map(|e| (e.id().to_string(), e.weight()))
        .collect();

    let _ = tx
        .send(SearchEvent::Start {
            query: query.raw.clone(),
            engines: engines.iter().map(|e| e.id().to_string()).collect(),
            cached: false,
        })
        .await;

    let mut set: JoinSet<(String, Result<Vec<RawHit>, EngineError>, u64)> = JoinSet::new();
    let deadline = ctx.deadline;
    let mut all_hits: Vec<RawHit> = Vec::new();
    let mut stats: Vec<EngineStat> = Vec::new();
    let mut ads_blocked: usize = 0;

    for engine in &engines {
        let id = engine.id().to_string();

        // Skip engines whose circuit is open; report it to the UI.
        if !ctx.breakers.allow(&id) {
            stats.push(EngineStat {
                engine: id.clone(),
                ok: false,
                hits: 0,
                elapsed_ms: 0,
                error: Some("circuit open — temporarily skipped".into()),
            });
            let _ = tx
                .send(SearchEvent::EngineError {
                    engine: id,
                    message: "circuit open — temporarily skipped".into(),
                })
                .await;
            continue;
        }

        // Respect the per-engine rate budget.
        if !ctx.rate.allow(&id) {
            stats.push(EngineStat {
                engine: id.clone(),
                ok: false,
                hits: 0,
                elapsed_ms: 0,
                error: Some("rate limited — skipped".into()),
            });
            let _ = tx
                .send(SearchEvent::EngineError {
                    engine: id,
                    message: "rate limited — skipped".into(),
                })
                .await;
            continue;
        }

        let engine = engine.clone();
        let ctx = ctx.clone();
        let query = query.clone();
        set.spawn(async move {
            let t = StdInstant::now();
            let id = engine.id().to_string();

            // Wait for a global concurrency slot, bounded by the engine timeout.
            let permit = match tokio::time::timeout(
                ctx.per_engine_timeout,
                ctx.limit.clone().acquire_owned(),
            )
            .await
            {
                Ok(Ok(permit)) => permit,
                _ => {
                    ctx.breakers.record(&id, false);
                    return (
                        id,
                        Err(EngineError::Timeout),
                        t.elapsed().as_millis() as u64,
                    );
                }
            };

            let res =
                match tokio::time::timeout(ctx.per_engine_timeout, engine.search(&ctx, &query))
                    .await
                {
                    Ok(r) => r,
                    Err(_) => Err(EngineError::Timeout),
                };
            drop(permit);
            ctx.breakers.record(&id, res.is_ok());
            (id, res, t.elapsed().as_millis() as u64)
        });
    }

    loop {
        tokio::select! {
            joined = set.join_next() => {
                match joined {
                    Some(Ok((engine, Ok(mut hits), ms))) => {
                        let before = hits.len();
                        if ctx.adblock.is_enabled() {
                            hits.retain(|hit| !ctx.adblock.is_blocked(&hit.url));
                        }
                        let removed = before.saturating_sub(hits.len());
                        if removed > 0 {
                            ads_blocked += removed;
                            ctx.adblock.record_blocked(removed as u64);
                        }
                        let count = hits.len();
                        stats.push(EngineStat {
                            engine: engine.clone(),
                            ok: true,
                            hits: count,
                            elapsed_ms: ms,
                            error: None,
                        });
                        let _ = tx
                            .send(SearchEvent::Partial {
                                engine,
                                hits: hits.clone(),
                                elapsed_ms: ms,
                            })
                            .await;
                        all_hits.extend(hits);
                    }
                    Some(Ok((engine, Err(err), ms))) => {
                        let message = err.to_string();
                        stats.push(EngineStat {
                            engine: engine.clone(),
                            ok: false,
                            hits: 0,
                            elapsed_ms: ms,
                            error: Some(message.clone()),
                        });
                        let _ = tx
                            .send(SearchEvent::EngineError { engine, message })
                            .await;
                    }
                    Some(Err(_join_error)) => {
                        // A task panicked; the engine is simply skipped.
                    }
                    None => break,
                }
            }
            _ = tokio::time::sleep_until(deadline) => {
                ctx.cancel.cancel();
                break;
            }
        }
    }

    // Stop any engine still in flight.
    ctx.cancel.cancel();
    set.abort_all();
    while set.join_next().await.is_some() {}

    stats.sort_by(|a, b| a.engine.cmp(&b.engine));

    let hits = rank::fuse(all_hits, &weights, rank::DEFAULT_PER_HOST_CAP);
    let outcome = SearchOutcome {
        hits,
        stats,
        elapsed_ms: started.elapsed().as_millis() as u64,
        cached: false,
        ads_blocked,
    };

    let _ = tx
        .send(SearchEvent::Final {
            outcome: outcome.clone(),
        })
        .await;

    outcome
}
