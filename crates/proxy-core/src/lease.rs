//! Transport-agnostic RAII ownership lease for in-flight messages.
//!
//! A `Lease` travels next to the received message bytes (out-of-band) and is settled
//! exactly once. Dropping an unsettled active lease automatically triggers `Settlement::Release`,
//! ensuring that panics, error returns, or forgotten settlements never leak transport buffers
//! or silently drop messages.

/// Final disposition of an in-flight message owned by a lease.
#[repr(C)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Settlement {
    /// Message was successfully processed or delivered to egress.
    Ack = 0,
    /// Message was rejected, corrupted, or dropped by a handler.
    Reject = 1,
    /// Message could not be processed and is released for redelivery or reclamation.
    Release = 2,
}

/// Safe Rust trait for transport-specific settlement callbacks.
pub trait Settler: Send + Sync {
    fn settle(&self, outcome: Settlement);
}

/// Out-of-band ownership of one transport-owned in-flight message.
///
/// Non-copyable, RAII-safe. Automatically settles with `Settlement::Release` if dropped while active.
#[derive(Default)]
pub struct Lease {
    settler: Option<Box<dyn Settler>>,
}

impl Lease {
    /// Creates an empty inactive lease.
    #[inline]
    pub const fn empty() -> Self {
        Self { settler: None }
    }

    /// Creates an active lease from a safe Rust `Settler` implementation.
    #[inline]
    pub fn from_settler<S: Settler + 'static>(settler: S) -> Self {
        Self {
            settler: Some(Box::new(settler)),
        }
    }

    /// Settles the lease with `outcome`. No-op if empty or already settled.
    #[inline]
    pub fn settle(&mut self, outcome: Settlement) {
        if let Some(settler) = self.settler.take() {
            settler.settle(outcome);
        }
    }

    /// Settles with `Settlement::Ack`.
    #[inline]
    pub fn ack(&mut self) {
        self.settle(Settlement::Ack);
    }

    /// Settles with `Settlement::Reject`.
    #[inline]
    pub fn reject(&mut self) {
        self.settle(Settlement::Reject);
    }

    /// Settles with `Settlement::Release`.
    #[inline]
    pub fn release(&mut self) {
        self.settle(Settlement::Release);
    }

    /// Disarms the lease without settling.
    #[inline]
    pub fn disarm(&mut self) {
        let _ = self.settler.take();
    }

    /// Returns true if the lease still owns an unsettled message.
    #[inline]
    pub fn is_active(&self) -> bool {
        self.settler.is_some()
    }
}

impl Drop for Lease {
    #[inline]
    fn drop(&mut self) {
        if let Some(settler) = self.settler.take() {
            settler.settle(Settlement::Release);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::{AtomicU32, Ordering};
    use std::sync::Arc;

    struct AtomicSettler(Arc<AtomicU32>);

    impl Settler for AtomicSettler {
        fn settle(&self, outcome: Settlement) {
            let v = match outcome {
                Settlement::Ack => 1,
                Settlement::Reject => 2,
                Settlement::Release => 3,
            };
            self.0.store(v, Ordering::SeqCst);
        }
    }

    #[test]
    fn test_safe_settler_trait_and_auto_release() {
        let state = Arc::new(AtomicU32::new(0));
        let mut lease = Lease::from_settler(AtomicSettler(state.clone()));
        assert!(lease.is_active());
        lease.ack();
        assert!(!lease.is_active());
        assert_eq!(state.load(Ordering::SeqCst), 1);

        let state2 = Arc::new(AtomicU32::new(0));
        {
            let _lease2 = Lease::from_settler(AtomicSettler(state2.clone()));
        }
        assert_eq!(state2.load(Ordering::SeqCst), 3);
    }

    #[test]
    fn test_lease_disarm() {
        let state = Arc::new(AtomicU32::new(0));
        {
            let mut lease = Lease::from_settler(AtomicSettler(state.clone()));
            assert!(lease.is_active());
            lease.disarm();
            assert!(!lease.is_active());
        }
        assert_eq!(state.load(Ordering::SeqCst), 0);
    }
}
