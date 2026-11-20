//! Transport-agnostic, zero-allocation RAII settlement token and lease.
//!
//! Matches `Backend::SettlementToken` and `Backend::Lease`.
//!
//! A `Lease` travels next to the received message bytes (out-of-band) and is settled
//! exactly once. Destroying an unsettled active lease automatically triggers `Settlement::Release`
//! (or `Reject`), ensuring that panics, error returns, or forgotten settlements never leak
//! transport buffers or silently drop messages.

use std::ffi::c_void;
use std::ops::Deref;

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

/// Function pointer invoked upon token settlement.
pub type SettlerFn = unsafe extern "C" fn(context: *mut c_void, outcome: Settlement);

/// Optional destructor function pointer invoked when the token is destroyed.
pub type DeleterFn = unsafe extern "C" fn(context: *mut c_void);

/// Type-erased, zero-allocation RAII settlement token for in-flight message ownership.
///
/// Wraps an opaque context pointer and C-ABI callback function pointers.
/// If dropped while still active, settles with `Settlement::Release` to guarantee safety.
pub struct SettlementToken {
    context: *mut c_void,
    settler: Option<SettlerFn>,
    deleter: Option<DeleterFn>,
}

// Safety: The context and callbacks must be thread-safe when passed across channels.
unsafe impl Send for SettlementToken {}
unsafe impl Sync for SettlementToken {}

impl Default for SettlementToken {
    #[inline]
    fn default() -> Self {
        Self {
            context: std::ptr::null_mut(),
            settler: None,
            deleter: None,
        }
    }
}

impl SettlementToken {
    /// Creates an active settlement token wrapping `context`.
    ///
    /// # Safety
    /// `context` must remain valid until `settler` or `deleter` is invoked.
    #[inline]
    pub unsafe fn new(
        context: *mut c_void,
        settler: SettlerFn,
        deleter: Option<DeleterFn>,
    ) -> Self {
        Self {
            context,
            settler: Some(settler),
            deleter,
        }
    }

    /// Settles the token with `outcome`. No-op if inactive or already settled.
    #[inline]
    pub fn settle(&mut self, outcome: Settlement) {
        if let Some(settler_fn) = self.settler.take() {
            unsafe {
                settler_fn(self.context, outcome);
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

    /// Disarms the settler so dropping does not invoke the settler callback.
    #[inline]
    pub fn disarm(&mut self) {
        self.settler = None;
    }

    /// Returns true if the token still owns an unsettled message.
    #[inline]
    pub fn is_active(&self) -> bool {
        self.settler.is_some()
    }

    /// Returns the raw context pointer (non-owning).
    #[inline]
    pub fn context(&self) -> *mut c_void {
        self.context
    }
}

impl Drop for SettlementToken {
    #[inline]
    fn drop(&mut self) {
        // If still active when dropped, release for redelivery/cleanup
        if let Some(settler_fn) = self.settler.take() {
            unsafe {
                settler_fn(self.context, Settlement::Release);
            }
        }
        if let Some(deleter_fn) = self.deleter.take() {
            unsafe {
                deleter_fn(self.context);
            }
        }
    }
}

/// Safe Rust trait for transport-specific settlement callbacks (avoids `void*` / `unsafe` in pure Rust).
pub trait Settler: Send + Sync {
    fn settle(&self, outcome: Settlement);
}

enum LeaseInner {
    Empty,
    Token(SettlementToken),
    Boxed(Option<Box<dyn Settler>>),
}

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
    pub fn empty() -> Self {
        Self {
            inner: LeaseInner::Empty,
        }
    }

    /// Creates an active lease wrapping a C-ABI `SettlementToken`.
    #[inline]
    pub fn from_token(token: SettlementToken) -> Self {
        Self {
            inner: LeaseInner::Token(token),
        }
    }

    /// Creates an active lease from a safe Rust `Settler` implementation.
    #[inline]
    pub fn from_settler<S: Settler + 'static>(settler: S) -> Self {
        Self {
            inner: LeaseInner::Boxed(Some(Box::new(settler))),
        }
    }

    /// Settles the lease with `outcome`.
    #[inline]
    pub fn settle(&mut self, outcome: Settlement) {
        match &mut self.inner {
            LeaseInner::Empty => {}
            LeaseInner::Token(token) => token.settle(outcome),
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
            LeaseInner::Token(token) => token.disarm(),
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
            LeaseInner::Token(token) => token.is_active(),
            LeaseInner::Boxed(opt) => opt.is_some(),
        }
    }

    /// Provides access to the underlying token if this lease wraps a `SettlementToken`.
    #[inline]
    pub fn token_mut(&mut self) -> Option<&mut SettlementToken> {
        match &mut self.inner {
            LeaseInner::Token(token) => Some(token),
            _ => None,
        }
    }
}

impl Drop for Lease {
    #[inline]
    fn drop(&mut self) {
        if let LeaseInner::Boxed(opt) = &mut self.inner {
            if let Some(settler) = opt.take() {
                settler.settle(Settlement::Release);
            }
        }
        // `LeaseInner::Token` handles auto-release in `SettlementToken::drop`.
    }
}

/// Externally owned read-only byte slice bound to its `Lease` owner.
///
/// Guarantees by construction that the slice cannot outlive or be detached from its `Lease`.
pub struct LeasedSlice {
    ptr: *const u8,
    len: usize,
    pub lease: Lease,
}

// Safety: The leased memory is valid and pinned for the lifetime of `lease`, which is `Send + Sync`.
unsafe impl Send for LeasedSlice {}
unsafe impl Sync for LeasedSlice {}

impl LeasedSlice {
    /// Creates a `LeasedSlice` from a raw byte slice and its owning `Lease`.
    ///
    /// # Safety
    /// The memory backing `slice` must remain valid until `lease` is settled or dropped.
    #[inline]
    pub unsafe fn from_raw_parts(ptr: *const u8, len: usize, lease: Lease) -> Self {
        Self { ptr, len, lease }
    }

    #[inline]
    pub fn as_slice(&self) -> &[u8] {
        if self.len == 0 {
            &[]
        } else {
            unsafe { std::slice::from_raw_parts(self.ptr, self.len) }
        }
    }
}

impl Deref for LeasedSlice {
    type Target = [u8];

    #[inline]
    fn deref(&self) -> &Self::Target {
        self.as_slice()
    }
}

impl AsRef<[u8]> for LeasedSlice {
    #[inline]
    fn as_ref(&self) -> &[u8] {
        self.as_slice()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::{AtomicU32, Ordering};

    struct TestContext {
        settled_outcome: AtomicU32,
        deleted: AtomicBool,
    }
    use std::sync::atomic::AtomicBool;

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
            let token = unsafe {
                SettlementToken::new(
                    &ctx as *const TestContext as *mut c_void,
                    test_settler,
                    Some(test_deleter),
                )
            };
            let mut lease = Lease::from_token(token);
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
            let token = unsafe {
                SettlementToken::new(
                    &ctx as *const TestContext as *mut c_void,
                    test_settler,
                    Some(test_deleter),
                )
            };
            let lease = Lease::from_token(token);
            assert!(lease.is_active());
            // drop without explicit settlement
        }
        // Auto settled as Release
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
