//! Diagnostic helpers matching `Common::Diagnostics`.

/// Returns true if an event with occurrence `count` should be logged under rate limiting.
///
/// Log immediately for initial occurrences (count <= 8) to ensure initial anomalies are visible,
/// then log periodically every 1,024 occurrences to prevent terminal / I/O flooding under
/// sustained malformed packet bursts or DoS attacks.
#[inline]
#[allow(clippy::manual_is_multiple_of)]
pub const fn should_log_event_count(count: u64) -> bool {
    count <= 8 || count % 1024 == 0
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_rate_limited_event_count() {
        for i in 1..=8 {
            assert!(should_log_event_count(i));
        }
        assert!(!should_log_event_count(9));
        assert!(!should_log_event_count(100));
        assert!(should_log_event_count(1024));
        assert!(!should_log_event_count(1025));
        assert!(should_log_event_count(2048));
    }
}
