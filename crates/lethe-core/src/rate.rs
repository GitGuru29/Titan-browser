//! Per-engine token-bucket rate limiting.
//!
//! Shared across requests so a burst of searches cannot hammer one upstream.
//! `per_minute == 0` disables limiting. The bucket capacity is one minute's
//! worth of tokens, which allows short bursts while enforcing the average.

use std::collections::HashMap;
use std::sync::Mutex;
use std::time::Instant;

struct Bucket {
    tokens: f64,
    last: Instant,
}

pub struct RateLimiter {
    inner: Mutex<HashMap<String, Bucket>>,
    per_second: f64,
    capacity: f64,
}

impl RateLimiter {
    pub fn new(per_minute: u32) -> Self {
        let per_second = per_minute as f64 / 60.0;
        Self::with_rate(per_second, (per_minute as f64).max(1.0))
    }

    /// Build from an explicit refill rate, mainly so tests can avoid slow
    /// wall-clock waits.
    fn with_rate(per_second: f64, capacity: f64) -> Self {
        Self {
            inner: Mutex::new(HashMap::new()),
            per_second,
            capacity,
        }
    }

    pub fn is_disabled(&self) -> bool {
        self.per_second <= 0.0
    }

    /// Try to take one token for `engine`. Non-blocking: returns `false` when
    /// the bucket is empty and the caller should skip this engine.
    pub fn allow(&self, engine: &str) -> bool {
        if self.is_disabled() {
            return true;
        }
        let Ok(mut guard) = self.inner.lock() else {
            return true;
        };
        let now = Instant::now();
        let bucket = guard.entry(engine.to_string()).or_insert(Bucket {
            tokens: self.capacity,
            last: now,
        });

        let elapsed = now.duration_since(bucket.last).as_secs_f64();
        bucket.tokens = (bucket.tokens + elapsed * self.per_second).min(self.capacity);
        bucket.last = now;

        if bucket.tokens >= 1.0 {
            bucket.tokens -= 1.0;
            true
        } else {
            false
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn disabled_always_allows() {
        let limiter = RateLimiter::new(0);
        assert!(limiter.is_disabled());
        for _ in 0..1000 {
            assert!(limiter.allow("e"));
        }
    }

    #[test]
    fn drains_then_refills() {
        // 2 tokens/sec refill, capacity 2: fast enough to observe in a test.
        let limiter = RateLimiter::with_rate(2.0, 2.0);
        assert!(limiter.allow("e"));
        assert!(limiter.allow("e"));
        assert!(!limiter.allow("e"));
        std::thread::sleep(std::time::Duration::from_millis(700));
        // ~1.4 tokens after 700 ms.
        assert!(limiter.allow("e"));
    }

    #[test]
    fn buckets_are_per_engine() {
        let limiter = RateLimiter::new(1);
        assert!(limiter.allow("a"));
        assert!(!limiter.allow("a"));
        assert!(limiter.allow("b"));
    }
}
