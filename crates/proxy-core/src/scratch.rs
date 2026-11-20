//! Unified, zero-allocation memory scratch manager adapting to transport memory models.
//!
//! Matches C++ `Core::Threading::Detail::IngressBatchScratch`.
//!
//! Encapsulates scratch buffer allocation and buffer pool slice acquisition:
//! - If `provides_own_memory == true` (SHM / Vendor): zero scratch memory is allocated.
//! - For synchronous execution (`SequentialStrategy`, `DedicatedThreadStrategy`):
//!   re-uses a cache-hot thread-local scratch buffer (`with_sync_slots`).
//! - For asynchronous dispatch (`ThreadPoolStrategy`):
//!   pre-acquires slices directly from `BufferPool` so sockets receive directly into pool memory.

use crate::pool::{BufferPool, PooledBuffer};
use crate::slot::BufferSlot;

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
            let mut empty_slots: [BufferSlot<'_>; BATCH_SIZE] = std::array::from_fn(|_| BufferSlot::empty());
            return action(&mut empty_slots);
        }

        let storage = self.storage.get_or_insert_with(|| {
            vec![vec![0u8; DEFAULT_SLOT_CAPACITY]; BATCH_SIZE]
        });

        let mut slots: Vec<BufferSlot<'_>> = storage
            .iter_mut()
            .map(|buf| BufferSlot::new(buf.as_mut_slice()))
            .collect();

        action(&mut slots)
    }
}

/// Ingress slot preparation result for asynchronous worker handoff (`ThreadPoolStrategy`).
pub enum IngressTarget {
    OwnMemory,
    Pooled(PooledBuffer),
    Fallback,
}

/// Scratch manager for asynchronous pool dispatch.
pub struct PooledScratch {
    fallback_buf: Vec<u8>,
}

impl Default for PooledScratch {
    fn default() -> Self {
        Self::new()
    }
}

impl PooledScratch {
    pub fn new() -> Self {
        Self {
            fallback_buf: vec![0u8; DEFAULT_SLOT_CAPACITY],
        }
    }

    /// Prepares a single slot for receiving, writing directly into `pool` if possible.
    pub fn with_slot<R, F>(
        &mut self,
        provides_own_memory: bool,
        pool: &BufferPool,
        action: F,
    ) -> (R, IngressTarget)
    where
        F: FnOnce(&mut BufferSlot<'_>) -> R,
    {
        if provides_own_memory {
            let mut slot = BufferSlot::empty();
            let res = action(&mut slot);
            (res, IngressTarget::OwnMemory)
        } else if let Some(mut pooled) = pool.acquire() {
            let res = {
                let mut slot = BufferSlot::new(pooled.as_mut_slice());
                action(&mut slot)
            };
            (res, IngressTarget::Pooled(pooled))
        } else {
            let res = {
                let mut slot = BufferSlot::new(&mut self.fallback_buf[..]);
                action(&mut slot)
            };
            (res, IngressTarget::Fallback)
        }
    }
}
