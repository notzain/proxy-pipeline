//! Unified, zero-allocation memory scratch manager adapting to transport memory models.
//!
//! Matches C++ `Core::Threading::Detail::IngressBatchScratch`.
//!
//! Encapsulates scratch buffer allocation and buffer pool slice acquisition:
//! - If `provides_own_memory == true` (SHM / Vendor): zero scratch memory is allocated.
//! - For synchronous execution (`SequentialStrategy`, `DedicatedThreadStrategy`):
//!   re-uses a cache-hot thread-local scratch buffer (`SyncScratch`).
//! - For asynchronous dispatch (`ThreadPoolStrategy`):
//!   pre-acquires slices directly from `BufferPool` so sockets receive directly into pool memory.

use crate::channel::{ChannelError, InputChannel};
use crate::envelope::PayloadFormat;
use crate::lease::{Lease, LeasedSlice};
use crate::pool::{BufferPool, PooledBuffer};
use crate::slot::BufferSlot;
use std::time::Duration;

pub const DEFAULT_SLOT_CAPACITY: usize = 65536;

/// Clean scratch buffer manager for synchronous strategies.
pub struct SyncScratch<const BATCH_SIZE: usize = 32> {
    storage: Option<Vec<Vec<u8>>>,
}

impl<const BATCH_SIZE: usize> Default for SyncScratch<BATCH_SIZE> {
    fn default() -> Self {
        Self::new()
    }
}

impl<const BATCH_SIZE: usize> SyncScratch<BATCH_SIZE> {
    pub fn new() -> Self {
        Self { storage: None }
    }

    /// Prepares slots and passes them to `action`.
    ///
    /// If `provides_own_memory` is true, passes empty slots (0 bytes allocated).
    /// Otherwise, provides slots wrapping the reusable cache-hot scratch buffer.
    pub fn with_slots<R, F>(&mut self, provides_own_memory: bool, action: F) -> R
    where
        F: FnOnce(&mut [BufferSlot<'_>]) -> R,
    {
        if provides_own_memory {
            let mut empty_slots: [BufferSlot<'_>; BATCH_SIZE] =
                std::array::from_fn(|_| BufferSlot::empty());
            return action(&mut empty_slots);
        }

        let storage = self
            .storage
            .get_or_insert_with(|| vec![vec![0u8; DEFAULT_SLOT_CAPACITY]; BATCH_SIZE]);

        let mut slots: Vec<BufferSlot<'_>> = storage
            .iter_mut()
            .map(|buf| BufferSlot::new(buf.as_mut_slice()))
            .collect();

        action(&mut slots)
    }
}

/// Owned ingress buffer produced by `PooledScratch::receive_batch`.
pub enum IngressBuffer {
    /// Zero-copy externally owned memory bound to its active `Lease`.
    Leased(LeasedSlice),
    /// Pre-allocated block from `BufferPool` (zero-copy).
    Pooled(PooledBuffer),
    /// Slice into `PooledScratch`'s fallback buffer (when pool was exhausted).
    Fallback(Vec<u8>),
}

/// Scratch manager for asynchronous batched pool dispatch (`ThreadPoolStrategy`).
pub struct PooledScratch<const BATCH_SIZE: usize = 32> {
    fallback_bufs: Option<Vec<Vec<u8>>>,
    pooled_bufs: Vec<Option<PooledBuffer>>,
    meta: Vec<(usize, PayloadFormat, Lease, Option<*const u8>)>,
}

impl<const BATCH_SIZE: usize> Default for PooledScratch<BATCH_SIZE> {
    fn default() -> Self {
        Self::new()
    }
}

impl<const BATCH_SIZE: usize> PooledScratch<BATCH_SIZE> {
    pub fn new() -> Self {
        Self {
            fallback_bufs: None,
            pooled_bufs: Vec::with_capacity(BATCH_SIZE),
            meta: Vec::with_capacity(BATCH_SIZE),
        }
    }

    /// Receives a batch of messages directly into `BufferPool` blocks (or empty slots if
    /// `channel.provides_own_memory()`), falling back to scratch buffers only if the pool is exhausted.
    pub fn receive_batch<F>(
        &mut self,
        channel: &mut dyn InputChannel,
        pool: &BufferPool,
        timeout: Option<Duration>,
        mut on_item: F,
    ) -> Result<usize, ChannelError>
    where
        F: FnMut(IngressBuffer, PayloadFormat, Lease),
    {
        let own_memory = channel.provides_own_memory();
        if own_memory {
            let mut slots: [BufferSlot<'_>; BATCH_SIZE] =
                std::array::from_fn(|_| BufferSlot::empty());
            let count = channel.receive_batch(&mut slots, timeout)?;
            for slot in slots.iter_mut().take(count) {
                let lease = std::mem::take(&mut slot.lease);
                let format = slot.format();
                let bytes = slot.filled_bytes();
                let leased = unsafe { LeasedSlice::from_raw_parts(bytes.as_ptr(), bytes.len(), lease) };
                on_item(IngressBuffer::Leased(leased), format, Lease::empty());
            }
            return Ok(count);
        }

        let can_direct_pool = pool.block_size() >= DEFAULT_SLOT_CAPACITY;
        self.pooled_bufs.clear();
        for _ in 0..BATCH_SIZE {
            self.pooled_bufs
                .push(if can_direct_pool { pool.acquire() } else { None });
        }

        let needs_fallback = self.pooled_bufs.iter().any(|p| p.is_none());
        if needs_fallback && self.fallback_bufs.is_none() {
            self.fallback_bufs = Some(vec![vec![0u8; DEFAULT_SLOT_CAPACITY]; BATCH_SIZE]);
        }

        self.meta.clear();
        let count = {
            let mut fallback_iter = self.fallback_bufs.as_deref_mut().map(|v| v.iter_mut());
            let mut slots: Vec<BufferSlot<'_>> = self
                .pooled_bufs
                .iter_mut()
                .map(|opt_pb| {
                    if let Some(pb) = opt_pb.as_mut() {
                        BufferSlot::new(pb.as_mut_slice())
                    } else if let Some(fb) = fallback_iter.as_mut().and_then(|it| it.next()) {
                        BufferSlot::new(fb.as_mut_slice())
                    } else {
                        BufferSlot::empty()
                    }
                })
                .collect();

            let count = channel.receive_batch(&mut slots, timeout)?;
            for slot in slots.iter_mut().take(count) {
                let lease = std::mem::take(&mut slot.lease);
                let format = slot.format();
                let leased_ptr = if slot.is_leased() {
                    Some(slot.filled_bytes().as_ptr())
                } else {
                    None
                };
                let len = slot.filled_bytes().len();
                self.meta.push((len, format, lease, leased_ptr));
            }
            count
        };

        // `slots` is dropped here, releasing borrows on `pooled_bufs` and `fallback_bufs`.
        // Unused pre-acquired `PooledBuffer`s beyond `count` are returned to the pool on clear/drop.
        for (i, (len, format, lease, leased_ptr)) in self.meta.drain(..).enumerate() {
            if let Some(ptr) = leased_ptr {
                let leased = unsafe { LeasedSlice::from_raw_parts(ptr, len, lease) };
                on_item(IngressBuffer::Leased(leased), format, Lease::empty());
            } else if let Some(mut pb) = self.pooled_bufs[i].take() {
                pb.set_len(len);
                on_item(IngressBuffer::Pooled(pb), format, lease);
            } else if let Some(fb_list) = &self.fallback_bufs {
                let copy = fb_list[i][..len].to_vec();
                on_item(IngressBuffer::Fallback(copy), format, lease);
            }
        }
        self.pooled_bufs.clear();

        Ok(count)
    }
}
