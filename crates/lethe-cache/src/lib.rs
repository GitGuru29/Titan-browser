//! A tiny in-memory, byte-budgeted LRU cache.
//!
//! Deliberately minimal: no persistence, no async, no dependencies. Because a
//! shared cache can be a cross-query side channel, `max_bytes = 0` disables it
//! entirely.

use std::collections::HashMap;
use std::sync::Mutex;
use std::time::{Duration, Instant};

struct Entry {
    value: String,
    inserted: Instant,
    weight: usize,
    tick: u64,
}

struct Inner {
    map: HashMap<String, Entry>,
    used: usize,
    tick: u64,
}

pub struct Cache {
    inner: Mutex<Inner>,
    max_bytes: usize,
    ttl: Duration,
}

impl Cache {
    pub fn new(max_bytes: usize, ttl: Duration) -> Self {
        Self {
            inner: Mutex::new(Inner {
                map: HashMap::new(),
                used: 0,
                tick: 0,
            }),
            max_bytes,
            ttl,
        }
    }

    pub fn enabled(&self) -> bool {
        self.max_bytes > 0
    }

    pub fn get(&self, key: &str) -> Option<String> {
        if self.max_bytes == 0 {
            return None;
        }
        let mut inner = self.inner.lock().ok()?;
        let now = Instant::now();
        let next_tick = inner.tick + 1;
        inner.tick = next_tick;

        if let Some(entry) = inner.map.get_mut(key) {
            if now.duration_since(entry.inserted) <= self.ttl {
                entry.tick = next_tick;
                return Some(entry.value.clone());
            }
            // Expired: remove it.
            let weight = entry.weight;
            inner.map.remove(key);
            inner.used = inner.used.saturating_sub(weight);
        }
        None
    }

    pub fn insert(&self, key: String, value: String) {
        if self.max_bytes == 0 {
            return;
        }
        let weight = key.len() + value.len();
        if weight > self.max_bytes {
            return;
        }
        let Ok(mut inner) = self.inner.lock() else {
            return;
        };

        let next_tick = inner.tick + 1;
        inner.tick = next_tick;

        // Replace an existing entry.
        if let Some(old) = inner.map.remove(&key) {
            inner.used = inner.used.saturating_sub(old.weight);
        }

        // Evict least-recently-used entries until it fits.
        while inner.used + weight > self.max_bytes {
            let victim = inner
                .map
                .iter()
                .min_by_key(|(_, e)| e.tick)
                .map(|(k, _)| k.clone());
            match victim {
                Some(k) => {
                    if let Some(e) = inner.map.remove(&k) {
                        inner.used = inner.used.saturating_sub(e.weight);
                    }
                }
                None => break,
            }
        }

        inner.used += weight;
        inner.map.insert(
            key,
            Entry {
                value,
                inserted: Instant::now(),
                weight,
                tick: next_tick,
            },
        );
    }

    pub fn used_bytes(&self) -> usize {
        self.inner.lock().map(|i| i.used).unwrap_or(0)
    }

    pub fn len(&self) -> usize {
        self.inner.lock().map(|i| i.map.len()).unwrap_or(0)
    }

    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn roundtrip() {
        let c = Cache::new(1024, Duration::from_secs(60));
        c.insert("k".into(), "hello".into());
        assert_eq!(c.get("k").as_deref(), Some("hello"));
        assert!(c.get("missing").is_none());
    }

    #[test]
    fn disabled_never_stores() {
        let c = Cache::new(0, Duration::from_secs(60));
        c.insert("k".into(), "v".into());
        assert!(c.get("k").is_none());
        assert_eq!(c.used_bytes(), 0);
    }

    #[test]
    fn evicts_to_stay_within_budget() {
        let c = Cache::new(20, Duration::from_secs(60));
        c.insert("a".into(), "0123456789".into()); // 1+10 = 11
        c.insert("b".into(), "0123456789".into()); // 11 -> total 22 > 20
        assert!(c.used_bytes() <= 20);
        assert_eq!(c.len(), 1);
    }

    #[test]
    fn ttl_expiry() {
        let c = Cache::new(1024, Duration::from_millis(1));
        c.insert("k".into(), "v".into());
        std::thread::sleep(Duration::from_millis(5));
        assert!(c.get("k").is_none());
    }
}
