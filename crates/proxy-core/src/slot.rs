//! Cohesive target buffer and ownership lease for vectorized batch ingress.
//!
//! Matches C++ `Backend::BufferSlot`.
//!
//! A slot is in one of two modes:
//! - **Written**: the transport copies a frame into `buffer`; `size` tracks the received bytes.
//! - **Leased**: the transport loans zero-copy external memory whose lifetime is tied to `lease`.

use crate::envelope::PayloadFormat;
use crate::lease::Lease;

/// Cohesive target buffer, received byte counter and ownership lease for vectorized batch ingress.
pub struct BufferSlot<'a> {
    pub buffer: &'a mut [u8],
    pub size: usize,
    pub lease: Lease,
    leased_view: Option<&'a [u8]>,
}

impl<'a> BufferSlot<'a> {
    /// Constructs a written-mode buffer slot wrapping the provided mutable slice.
    #[inline]
    pub fn new(buffer: &'a mut [u8]) -> Self {
        Self {
            buffer,
            size: 0,
            lease: Lease::empty(),
            leased_view: None,
        }
    }

    /// Constructs an empty buffer slot for channels that provide their own memory.
    #[inline]
    pub fn empty() -> Self {
        Self {
            buffer: &mut [],
            size: 0,
            lease: Lease::empty(),
            leased_view: None,
        }
    }

    /// Resets the slot for the next receive pass, releasing any lingering lease.
    #[inline]
    pub fn reset(&mut self) {
        self.size = 0;
        self.lease.release();
        self.leased_view = None;
    }

    /// Switches the slot to leased zero-copy mode exposing `view` tied to `owner`.
    #[inline]
    pub fn assign_leased(&mut self, view: &'a [u8], owner: Lease) {
        self.size = view.len();
        self.lease = owner;
        self.leased_view = Some(view);
    }

    /// Returns true if the slot references leased external memory rather than `buffer`.
    #[inline]
    pub fn is_leased(&self) -> bool {
        self.leased_view.is_some()
    }

    /// Returns how the populated bytes must be interpreted (`Raw` when leased, `Enveloped` otherwise).
    #[inline]
    pub fn format(&self) -> PayloadFormat {
        if self.leased_view.is_some() {
            PayloadFormat::Raw
        } else {
            PayloadFormat::Enveloped
        }
    }

    /// Returns a slice over the populated bytes.
    #[inline]
    pub fn filled_bytes(&self) -> &[u8] {
        if let Some(view) = self.leased_view {
            view
        } else {
            let len = self.size.min(self.buffer.len());
            &self.buffer[..len]
        }
    }
}
