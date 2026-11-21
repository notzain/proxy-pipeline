//! High-performance lock-free telemetry counters and latency histograms.
//!
//! Matches `Core::Telemetry::MetricsRegistry`, `Counter`, and `Histogram`.

use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex, OnceLock};
use std::collections::HashMap;

/// Lock-free 64-bit monotonically increasing atomic counter.
#[derive(Default)]
pub struct Counter {
    val: AtomicU64,
}

impl Counter {
    #[inline]
    pub fn increment(&self) {
        self.add(1);
    }

    #[inline]
    pub fn add(&self, delta: u64) {
        self.val.fetch_add(delta, Ordering::Relaxed);
    }

    #[inline]
    pub fn value(&self) -> u64 {
        self.val.load(Ordering::Relaxed)
    }
}

/// Bucket definition for latency histograms.
pub struct Bucket {
    pub upper_bound: f64,
    pub count: AtomicU64,
}

impl Bucket {
    #[inline]
    pub fn new(upper_bound: f64) -> Self {
        Self {
            upper_bound,
            count: AtomicU64::new(0),
        }
    }
}

/// Lock-free fixed-bucket latency histogram.
pub struct Histogram {
    buckets: Vec<Bucket>,
    total_count: AtomicU64,
}

impl Default for Histogram {
    fn default() -> Self {
        Self::with_default_latency_bounds()
    }
}

impl Histogram {
    /// Creates a default latency histogram with standard microsecond bucket bounds:
    /// [1.0, 5.0, 10.0, 25.0, 50.0, 100.0, 250.0, 500.0, 1000.0, 2500.0, 5000.0, 10000.0, 50000.0]
    pub fn with_default_latency_bounds() -> Self {
        let bounds = [
            1.0, 5.0, 10.0, 25.0, 50.0, 100.0, 250.0, 500.0, 1000.0, 2500.0, 5000.0, 10000.0,
            50000.0,
        ];
        let buckets = bounds.iter().map(|&b| Bucket::new(b)).collect();
        Self {
            buckets,
            total_count: AtomicU64::new(0),
        }
    }

    /// Observes a duration sample into the matching cumulative buckets.
    #[inline]
    pub fn observe(&self, sample: f64) {
        self.total_count.fetch_add(1, Ordering::Relaxed);
        for bucket in &self.buckets {
            if sample <= bucket.upper_bound {
                bucket.count.fetch_add(1, Ordering::Relaxed);
            }
        }
    }

    #[inline]
    pub fn count(&self) -> u64 {
        self.total_count.load(Ordering::Relaxed)
    }
}

/// Thread-safe telemetry registry.
#[derive(Default)]
pub struct MetricsRegistry {
    counters: Mutex<HashMap<String, Arc<Counter>>>,
    histograms: Mutex<HashMap<String, Arc<Histogram>>>,
}

impl MetricsRegistry {
    pub fn new() -> Self {
        Self::default()
    }

    /// Global shared registry convenience instance.
    pub fn global() -> &'static MetricsRegistry {
        static INSTANCE: OnceLock<MetricsRegistry> = OnceLock::new();
        INSTANCE.get_or_init(MetricsRegistry::new)
    }

    /// Retrieves or registers a named counter.
    pub fn counter(&self, name: &str) -> Arc<Counter> {
        let mut map = self.counters.lock().unwrap();
        map.entry(name.to_string())
            .or_insert_with(|| Arc::new(Counter::default()))
            .clone()
    }

    /// Retrieves or registers a default latency histogram.
    pub fn latency_histogram(&self, name: &str) -> Arc<Histogram> {
        let mut map = self.histograms.lock().unwrap();
        map.entry(name.to_string())
            .or_insert_with(|| Arc::new(Histogram::default()))
            .clone()
    }
}

/// Helper to get current epoch nanoseconds matching `Common::Compat::toEpochNs(nowUtc())`.
#[inline]
pub fn now_epoch_ns() -> u64 {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos() as u64
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_counter() {
        let c = Counter::default();
        c.increment();
        c.add(10);
        assert_eq!(c.value(), 11);
    }

    #[test]
    fn test_histogram() {
        let h = Histogram::default();
        h.observe(4.0);
        h.observe(20.0);
        assert_eq!(h.count(), 2);
    }
}
