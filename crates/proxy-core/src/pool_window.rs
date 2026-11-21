//! Persistent per-channel window of pre-claimed `PooledBuffer`s.
//!
//! Pure safe Rust:
//! - Refills only the `K` slots consumed by the previous `receive_batch()` call.
//! - Unfilled `PooledBuffer`s remain staged across calls (0 atomic operations on timeout).

use crate::pool::{BufferPool, PooledBuffer};

pub struct StagedPoolWindow<const MAX_BATCH: usize = 64> {
    pool: BufferPool,
    slots: [Option<PooledBuffer>; MAX_BATCH],
    staged_count: usize,
}

impl<const MAX_BATCH: usize> StagedPoolWindow<MAX_BATCH> {
    pub fn new(pool: BufferPool) -> Self {
        Self {
            pool,
            slots: std::array::from_fn(|_| None),
            staged_count: 0,
        }
    }

    pub fn with_default_pool() -> Self {
        Self::new(BufferPool::default())
    }

    /// Ensures at least `target_count` (clamped to `MAX_BATCH`) blocks are staged and ready for writing.
    pub fn prepare(&mut self, target_count: usize) -> usize {
        let limit = target_count.min(MAX_BATCH);
        while self.staged_count < limit {
            let Some(buf) = self.pool.acquire() else {
                break;
            };
            self.slots[self.staged_count] = Some(buf);
            self.staged_count += 1;
        }
        self.staged_count
    }

    /// Returns a mutable byte slice into the `idx`-th staged block.
    #[inline]
    pub fn writable_mut(&mut self, idx: usize) -> &mut [u8] {
        self.slots[idx]
            .as_mut()
            .expect("staged slot must be prepared")
            .as_mut_slice()
    }

    /// Takes ownership of the `idx`-th staged `PooledBuffer` and sets its populated byte length.
    #[inline]
    pub fn take_populated(&mut self, idx: usize, len: usize) -> PooledBuffer {
        let mut buf = self.slots[idx]
            .take()
            .expect("staged slot must be prepared");
        buf.set_len(len);
        buf
    }

    /// Compacts remaining unused staged blocks after the first `count` slots were taken.
    pub fn consume_first(&mut self, count: usize) {
        if count == 0 {
            return;
        }
        if count >= self.staged_count {
            for slot in &mut self.slots[..self.staged_count] {
                *slot = None;
            }
            self.staged_count = 0;
            return;
        }

        let remaining = self.staged_count - count;
        for i in 0..remaining {
            self.slots[i] = self.slots[i + count].take();
        }
        for i in remaining..self.staged_count {
            self.slots[i] = None;
        }
        self.staged_count = remaining;
    }

    #[inline]
    pub fn staged_count(&self) -> usize {
        self.staged_count
    }

    #[inline]
    pub fn pool(&self) -> &BufferPool {
        &self.pool
    }
}
