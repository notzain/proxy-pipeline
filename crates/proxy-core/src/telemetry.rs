//! Telemetry helpers.
//!
//! Metrics are emitted through the standard `metrics` facade crate (`metrics::counter!`,
//! `metrics::histogram!`), allowing any `metrics`-compatible exporter or test recorder to be
//! installed at the binary boundary.

/// Helper to get current epoch nanoseconds.
#[inline]
pub fn now_epoch_ns() -> u64 {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos() as u64
}
