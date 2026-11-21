//! Transport-agnostic, zero-allocation RAII ownership lease for in-flight messages.
//!
//! Matches C++ `Backend::Lease`.
//!
//! A `Lease` travels next to the received message bytes (out-of-band) and is settled
//! exactly once. Destroying an unsettled active lease automatically triggers `Settlement::Release`
//! (and `deleter` if provided), ensuring that panics, error returns, or forgotten settlements
//! never leak transport buffers or silently drop messages.

use std::ffi::c_void;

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

/// Function pointer invoked upon lease settlement.
pub type SettlerFn = unsafe extern "C" fn(context: *mut c_void, outcome: Settlement);

/// Optional destructor function pointer invoked when the lease is destroyed.
pub type DeleterFn = unsafe extern "C" fn(context: *mut c_void);

/// Safe Rust trait for transport-specific settlement callbacks (avoids `void*` / `unsafe` in pure Rust).
pub trait Settler: Send + Sync {
    fn settle(&self, outcome: Settlement);
}

enum LeaseInner {
    Empty,
    Raw {
        context: *mut c_void,
        settler: Option<SettlerFn>,
        deleter: Option<DeleterFn>,
    },
    Boxed(Option<Box<dyn Settler>>),
}

// Safety: `context` and callbacks must be thread-safe when passed across channels.
unsafe impl Send for LeaseInner {}
unsafe impl Sync for LeaseInner {}

/// Out-of-band ownership of one transport-owned in-flight message.
///
/// Non-copyable, RAII-safe. Automatically settles with `Settlement::Release` if dropped while active.
pub struct Lease {
    inner: LeaseInner,
}

impl Default for Lease {
    #[inline]
    fn default() -> Self {
        Self::empty()
    }
}

impl Lease {
    /// Creates an empty inactive lease.
    #[inline]
    pub const fn empty() -> Self {
        Self {
            inner: LeaseInner::Empty,
        }
    }

    /// Creates an active zero-allocation lease wrapping a raw `context` and C-ABI callbacks.
    ///
    /// # Safety
    /// `context` must remain valid until `settler` or `deleter` is invoked.
    #[inline]
    pub unsafe fn from_raw(
        context: *mut c_void,
        settler: SettlerFn,
        deleter: Option<DeleterFn>,
    ) -> Self {
        Self {
            inner: LeaseInner::Raw {
                context,
                settler: Some(settler),
                deleter,
            },
        }
    }

    /// Creates an active lease from a safe Rust `Settler` implementation.
    #[inline]
    pub fn from_settler<S: Settler + 'static>(settler: S) -> Self {
        Self {
            inner: LeaseInner::Boxed(Some(Box::new(settler))),
        }
    }

    /// Settles the lease with `outcome`. No-op if empty or already settled.
    #[inline]
    pub fn settle(&mut self, outcome: Settlement) {
        match &mut self.inner {
            LeaseInner::Empty => {}
            LeaseInner::Raw {
                context, settler, ..
            } => {
                if let Some(settler_fn) = settler.take() {
                    unsafe {
                        settler_fn(*context, outcome);
                    }
                }
            }
            LeaseInner::Boxed(opt) => {
                if let Some(settler) = opt.take() {
                    settler.settle(outcome);
                }
            }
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
        match &mut self.inner {
            LeaseInner::Empty => {}
            LeaseInner::Raw { settler, .. } => {
                *settler = None;
            }
            LeaseInner::Boxed(opt) => {
                let _ = opt.take();
            }
        }
    }

    /// Returns true if the lease still owns an unsettled message.
    #[inline]
    pub fn is_active(&self) -> bool {
        match &self.inner {
            LeaseInner::Empty => false,
            LeaseInner::Raw { settler, .. } => settler.is_some(),
            LeaseInner::Boxed(opt) => opt.is_some(),
        }
    }

    /// Returns the raw context pointer if this lease is `Raw`.
    #[inline]
    pub fn context(&self) -> Option<*mut c_void> {
        match &self.inner {
            LeaseInner::Raw { context, .. } => Some(*context),
            _ => None,
        }
    }
}

impl Drop for Lease {
    #[inline]
    fn drop(&mut self) {
        match &mut self.inner {
            LeaseInner::Empty => {}
            LeaseInner::Raw {
                context,
                settler,
                deleter,
            } => {
                if let Some(settler_fn) = settler.take() {
                    unsafe {
                        settler_fn(*context, Settlement::Release);
                    }
                }
                if let Some(deleter_fn) = deleter.take() {
                    unsafe {
                        deleter_fn(*context);
                    }
                }
            }
            LeaseInner::Boxed(opt) => {
                if let Some(settler) = opt.take() {
                    settler.settle(Settlement::Release);
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::{AtomicBool, AtomicU32, Ordering};

    struct TestContext {
        settled_outcome: AtomicU32,
        deleted: AtomicBool,
    }

    unsafe extern "C" fn test_settler(context: *mut c_void, outcome: Settlement) {
        let ctx = &*(context as *const TestContext);
        let val = match outcome {
            Settlement::Ack => 1,
            Settlement::Reject => 2,
            Settlement::Release => 3,
        };
        ctx.settled_outcome.store(val, Ordering::SeqCst);
    }

    unsafe extern "C" fn test_deleter(context: *mut c_void) {
        let ctx = &*(context as *const TestContext);
        ctx.deleted.store(true, Ordering::SeqCst);
    }

    #[test]
    fn test_lease_ack() {
        let ctx = TestContext {
            settled_outcome: AtomicU32::new(0),
            deleted: AtomicBool::new(false),
        };
        {
            let mut lease = unsafe {
                Lease::from_raw(
                    &ctx as *const TestContext as *mut c_void,
                    test_settler,
                    Some(test_deleter),
                )
            };
            assert!(lease.is_active());
            lease.ack();
            assert!(!lease.is_active());
        }
        assert_eq!(ctx.settled_outcome.load(Ordering::SeqCst), 1);
        assert!(ctx.deleted.load(Ordering::SeqCst));
    }

    #[test]
    fn test_lease_auto_release_on_drop() {
        let ctx = TestContext {
            settled_outcome: AtomicU32::new(0),
            deleted: AtomicBool::new(false),
        };
        {
            let lease = unsafe {
                Lease::from_raw(
                    &ctx as *const TestContext as *mut c_void,
                    test_settler,
                    Some(test_deleter),
                )
            };
            assert!(lease.is_active());
        }
        assert_eq!(ctx.settled_outcome.load(Ordering::SeqCst), 3);
        assert!(ctx.deleted.load(Ordering::SeqCst));
    }

    #[test]
    fn test_safe_settler_trait() {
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
}
