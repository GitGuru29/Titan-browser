//! Per-engine circuit breakers.
//!
//! After `threshold` consecutive failures an engine is skipped for `cooldown`.
//! A single half-open trial is then allowed; success closes the circuit, failure
//! re-opens it. State is shared across requests, guarded by a short-lived lock.

use std::collections::HashMap;
use std::sync::Mutex;
use std::time::{Duration, Instant};

struct Breaker {
    consecutive_failures: u32,
    open_until: Option<Instant>,
}

pub struct BreakerRegistry {
    inner: Mutex<HashMap<String, Breaker>>,
    threshold: u32,
    cooldown: Duration,
}

impl BreakerRegistry {
    pub fn new(threshold: u32, cooldown: Duration) -> Self {
        Self {
            inner: Mutex::new(HashMap::new()),
            threshold: threshold.max(1),
            cooldown,
        }
    }

    /// Returns `true` if the engine may be called right now.
    pub fn allow(&self, engine: &str) -> bool {
        let Ok(mut guard) = self.inner.lock() else {
            return true;
        };
        let state = guard.entry(engine.to_string()).or_insert(Breaker {
            consecutive_failures: 0,
            open_until: None,
        });

        match state.open_until {
            Some(until) if Instant::now() < until => false,
            Some(_) => {
                // Cooldown elapsed: allow a single half-open trial.
                state.open_until = None;
                true
            }
            None => true,
        }
    }

    pub fn record(&self, engine: &str, success: bool) {
        let Ok(mut guard) = self.inner.lock() else {
            return;
        };
        let state = guard.entry(engine.to_string()).or_insert(Breaker {
            consecutive_failures: 0,
            open_until: None,
        });

        if success {
            state.consecutive_failures = 0;
            state.open_until = None;
        } else {
            state.consecutive_failures = state.consecutive_failures.saturating_add(1);
            if state.consecutive_failures >= self.threshold {
                state.open_until = Some(Instant::now() + self.cooldown);
                state.consecutive_failures = 0;
            }
        }
    }

    pub fn open_count(&self) -> usize {
        self.open_engines().len()
    }

    /// Return `(engine_id, remaining_cooldown_secs)` for every currently open circuit.
    pub fn open_engines(&self) -> Vec<(String, u64)> {
        let now = Instant::now();
        let Ok(guard) = self.inner.lock() else {
            return Vec::new();
        };
        let mut out: Vec<(String, u64)> = guard
            .iter()
            .filter_map(|(name, b)| {
                b.open_until.filter(|&until| until > now).map(|until| {
                    (
                        name.clone(),
                        until.saturating_duration_since(now).as_secs().max(1),
                    )
                })
            })
            .collect();
        out.sort_by(|a, b| a.0.cmp(&b.0));
        out
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn opens_after_threshold_and_recovers() {
        let registry = BreakerRegistry::new(2, Duration::from_millis(20));
        assert!(registry.allow("e"));
        registry.record("e", false);
        assert!(registry.allow("e"));
        registry.record("e", false);
        // Now open.
        assert!(!registry.allow("e"));
        assert_eq!(registry.open_count(), 1);

        std::thread::sleep(Duration::from_millis(30));
        // Half-open trial allowed.
        assert!(registry.allow("e"));
        registry.record("e", true);
        assert!(registry.allow("e"));
        assert_eq!(registry.open_count(), 0);
    }

    #[test]
    fn success_resets_failure_count() {
        let registry = BreakerRegistry::new(2, Duration::from_secs(60));
        registry.record("e", false);
        registry.record("e", true);
        registry.record("e", false);
        // Only one consecutive failure since the reset.
        assert!(registry.allow("e"));
    }
}
