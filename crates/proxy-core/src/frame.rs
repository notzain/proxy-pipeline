//! Idiomatic zero-copy ingress message descriptor backed by a typed ownership enum.
//!
//! `IngressFrame` uses `FrameBacking` so safe Rust transports (`PooledBuffer`, `'static` slices)
//! require zero `unsafe` code, while external zero-copy transports (SHM mmap rings, Vendor C SDKs)
//! can attach a zero-allocation `Lease` without heap-allocating per frame.

use crate::envelope::{EnvelopeError, MessageView, PayloadFormat};
use crate::lease::{Lease, Settlement};
use crate::pool::PooledBuffer;

pub enum FrameBacking {
    Empty,
    /// Pool-backed message: 100% safe Rust; dropping returns the block to `BufferPool`.
    Pooled(PooledBuffer),
    /// Heap-backed message for oversized frames exceeding `BufferPool::block_size()`.
    Owned(Vec<u8>),
    /// Static/test slice with an optional settlement lease.
    Static(&'static [u8], Lease),
    /// Zero-copy externally pinned slice (e.g. SHM ring slot or C Vendor SDK buffer) owned by `Lease`.
    Raw {
        ptr: *const u8,
        len: usize,
        lease: Lease,
    },
}

// Safety: `PooledBuffer` is `Send + Sync`, and `Raw` memory is pinned by `Lease` (`Send + Sync`).
unsafe impl Send for FrameBacking {}
unsafe impl Sync for FrameBacking {}

/// Cache-line-aligned zero-copy ingress message descriptor.
#[repr(C, align(64))]
pub struct IngressFrame {
    backing: FrameBacking,
    timestamp_ns: u64,
    channel_idx: u16,
    format: PayloadFormat,
}

impl Default for IngressFrame {
    #[inline]
    fn default() -> Self {
        Self::empty()
    }
}

impl IngressFrame {
    #[inline]
    pub const fn empty() -> Self {
        Self {
            backing: FrameBacking::Empty,
            timestamp_ns: 0,
            channel_idx: 0,
            format: PayloadFormat::Enveloped,
        }
    }

    /// Resets the frame to empty, releasing any active backing/lease.
    #[inline]
    pub fn reset(&mut self) {
        self.backing = FrameBacking::Empty;
        self.timestamp_ns = 0;
        self.channel_idx = 0;
        self.format = PayloadFormat::Enveloped;
    }

    /// Populates the frame with a safe `PooledBuffer` from `BufferPool`.
    #[inline]
    pub fn assign_pooled(&mut self, buf: PooledBuffer, format: PayloadFormat) {
        self.backing = FrameBacking::Pooled(buf);
        self.format = format;
    }

    /// Populates the frame with an owned heap `Vec<u8>` (e.g. oversized stream frames).
    #[inline]
    pub fn assign_owned(&mut self, buf: Vec<u8>, format: PayloadFormat) {
        self.backing = FrameBacking::Owned(buf);
        self.format = format;
    }

    /// Populates the frame with a `'static` slice and an optional `Lease`.
    #[inline]
    pub fn assign_static(&mut self, bytes: &'static [u8], lease: Lease, format: PayloadFormat) {
        self.backing = FrameBacking::Static(bytes, lease);
        self.format = format;
    }

    /// Populates the frame with an externally pinned zero-copy slice and its ownership `Lease`.
    ///
    /// # Safety
    /// The memory backing `(ptr, len)` must remain valid and immutable until `lease` is settled or dropped.
    #[inline]
    pub unsafe fn assign_raw_parts(
        &mut self,
        ptr: *const u8,
        len: usize,
        lease: Lease,
        format: PayloadFormat,
    ) {
        self.backing = FrameBacking::Raw { ptr, len, lease };
        self.format = format;
    }

    /// Returns the populated read-only byte slice.
    #[inline]
    pub fn payload(&self) -> &[u8] {
        match &self.backing {
            FrameBacking::Empty => &[],
            FrameBacking::Pooled(buf) => buf.as_slice(),
            FrameBacking::Owned(buf) => buf.as_slice(),
            FrameBacking::Static(bytes, _) => bytes,
            FrameBacking::Raw { ptr, len, .. } => {
                if *len == 0 || ptr.is_null() {
                    &[]
                } else {
                    unsafe { std::slice::from_raw_parts(*ptr, *len) }
                }
            }
        }
    }

    /// Settles the frame's ownership lease (and releases pooled backing when settled).
    #[inline]
    pub fn settle(&mut self, outcome: Settlement) {
        match &mut self.backing {
            FrameBacking::Empty => {}
            FrameBacking::Pooled(_) | FrameBacking::Owned(_) => {
                self.backing = FrameBacking::Empty;
            }
            FrameBacking::Static(_, lease) | FrameBacking::Raw { lease, .. } => {
                lease.settle(outcome);
            }
        }
    }

    #[inline]
    pub fn is_lease_active(&self) -> bool {
        match &self.backing {
            FrameBacking::Empty => false,
            FrameBacking::Pooled(_) | FrameBacking::Owned(_) => true,
            FrameBacking::Static(_, lease) | FrameBacking::Raw { lease, .. } => lease.is_active(),
        }
    }

    #[inline]
    pub fn len(&self) -> usize {
        self.payload().len()
    }

    #[inline]
    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }

    #[inline]
    pub fn format(&self) -> PayloadFormat {
        self.format
    }

    #[inline]
    pub fn channel_idx(&self) -> u16 {
        self.channel_idx
    }

    #[inline]
    pub fn set_channel_idx(&mut self, idx: u16) {
        self.channel_idx = idx;
    }

    #[inline]
    pub fn set_timestamp_ns(&mut self, ts: u64) {
        self.timestamp_ns = ts;
    }

    #[inline]
    pub fn resolve_message_view(&self) -> Result<MessageView<'_>, EnvelopeError> {
        MessageView::parse_with_timestamp(self.payload(), self.format, self.timestamp_ns)
    }
}
