//! High-performance fixed-block lock-free buffer pool.
//!
//! Pre-allocates a stationary arena of blocks (default: 4096 blocks * 64 KB) wrapped in `UnsafeCell`.
//! Acquiring and releasing blocks is zero-allocation and lock-free using a 64-bit tagged Treiber stack.

use std::cell::UnsafeCell;
use std::sync::atomic::{AtomicU32, AtomicU64, AtomicUsize, Ordering};
use std::sync::Arc;

pub const DEFAULT_BLOCK_SIZE: usize = 65536;
pub const DEFAULT_BLOCK_COUNT: usize = 4096;
const INVALID_INDEX: u32 = u32::MAX;

struct PoolInner {
    block_size: usize,
    block_count: usize,
    storage: Box<[UnsafeCell<u8>]>,
    next_free: Box<[AtomicU32]>,
    head: AtomicU64,
    available: AtomicUsize,
}

// Safety: Each block_index is exclusively owned while popped from the Treiber stack.
unsafe impl Send for PoolInner {}
unsafe impl Sync for PoolInner {}

impl PoolInner {
    #[inline]
    fn pack_head(tag: u32, index: u32) -> u64 {
        ((tag as u64) << 32) | (index as u64)
    }

    #[inline]
    fn unpack_index(packed: u64) -> u32 {
        (packed & 0xFFFF_FFFF) as u32
    }

    #[inline]
    fn unpack_tag(packed: u64) -> u32 {
        (packed >> 32) as u32
    }

    fn pop_free_index(&self) -> Option<u32> {
        let mut head = self.head.load(Ordering::Acquire);
        loop {
            let idx = Self::unpack_index(head);
            if idx == INVALID_INDEX {
                return None;
            }
            let next = self.next_free[idx as usize].load(Ordering::Relaxed);
            let desired = Self::pack_head(Self::unpack_tag(head).wrapping_add(1), next);
            match self.head.compare_exchange_weak(
                head,
                desired,
                Ordering::AcqRel,
                Ordering::Acquire,
            ) {
                Ok(_) => {
                    self.available.fetch_sub(1, Ordering::Relaxed);
                    return Some(idx);
                }
                Err(observed) => head = observed,
            }
        }
    }

    #[inline]
    fn release(&self, block_index: usize) {
        debug_assert!(block_index < self.block_count);
        let idx = block_index as u32;
        let mut head = self.head.load(Ordering::Relaxed);
        loop {
            self.next_free[idx as usize].store(Self::unpack_index(head), Ordering::Relaxed);
            let desired = Self::pack_head(Self::unpack_tag(head).wrapping_add(1), idx);
            match self.head.compare_exchange_weak(
                head,
                desired,
                Ordering::Release,
                Ordering::Relaxed,
            ) {
                Ok(_) => {
                    self.available.fetch_add(1, Ordering::Relaxed);
                    return;
                }
                Err(observed) => head = observed,
            }
        }
    }

    #[inline]
    fn block_ptr(&self, idx: usize) -> *mut u8 {
        let offset = idx * self.block_size;
        self.storage[offset].get()
    }
}

/// Thread-safe pre-allocated pool of fixed-size byte buffers.
#[derive(Clone)]
pub struct BufferPool {
    inner: Arc<PoolInner>,
}

impl Default for BufferPool {
    fn default() -> Self {
        Self::new(DEFAULT_BLOCK_SIZE, DEFAULT_BLOCK_COUNT)
    }
}

impl BufferPool {
    pub fn new(block_size: usize, block_count: usize) -> Self {
        let total_bytes = block_size * block_count;
        let storage: Box<[UnsafeCell<u8>]> = (0..total_bytes)
            .map(|_| UnsafeCell::new(0u8))
            .collect::<Vec<_>>()
            .into_boxed_slice();

        let next_free: Box<[AtomicU32]> = (0..block_count)
            .map(|i| {
                let next = if i + 1 < block_count {
                    (i + 1) as u32
                } else {
                    INVALID_INDEX
                };
                AtomicU32::new(next)
            })
            .collect::<Vec<_>>()
            .into_boxed_slice();

        let initial_head = if block_count > 0 {
            PoolInner::pack_head(0, 0)
        } else {
            PoolInner::pack_head(0, INVALID_INDEX)
        };

        Self {
            inner: Arc::new(PoolInner {
                block_size,
                block_count,
                storage,
                next_free,
                head: AtomicU64::new(initial_head),
                available: AtomicUsize::new(block_count),
            }),
        }
    }

    /// Acquires a pooled RAII buffer. Returns `None` if the pool is exhausted.
    #[inline]
    pub fn acquire(&self) -> Option<PooledBuffer> {
        let index = self.inner.pop_free_index()? as usize;
        Some(PooledBuffer {
            pool: self.inner.clone(),
            block_index: index,
            len: 0,
        })
    }

    #[inline]
    pub fn block_size(&self) -> usize {
        self.inner.block_size
    }

    #[inline]
    pub fn block_count(&self) -> usize {
        self.inner.block_count
    }

    #[inline]
    pub fn available(&self) -> usize {
        self.inner.available.load(Ordering::Relaxed)
    }
}

/// RAII handle to a buffer block loaned from `BufferPool`.
///
/// Automatically returns the block index to the pool when dropped.
pub struct PooledBuffer {
    pool: Arc<PoolInner>,
    block_index: usize,
    len: usize,
}

impl PooledBuffer {
    #[inline]
    pub fn copy_from(&mut self, src: &[u8]) {
        let max_len = src.len().min(self.pool.block_size);
        let ptr = self.pool.block_ptr(self.block_index);
        // Safety: Each block_index is exclusively owned while checked out of the pool.
        unsafe {
            std::ptr::copy_nonoverlapping(src.as_ptr(), ptr, max_len);
        }
        self.len = max_len;
    }

    #[inline]
    pub fn as_slice(&self) -> &[u8] {
        let ptr = self.pool.block_ptr(self.block_index) as *const u8;
        unsafe { std::slice::from_raw_parts(ptr, self.len) }
    }

    #[inline]
    pub fn as_mut_slice(&mut self) -> &mut [u8] {
        let ptr = self.pool.block_ptr(self.block_index);
        unsafe { std::slice::from_raw_parts_mut(ptr, self.pool.block_size) }
    }

    #[inline]
    pub fn set_len(&mut self, len: usize) {
        self.len = len.min(self.pool.block_size);
    }

    #[inline]
    pub fn len(&self) -> usize {
        self.len
    }

    #[inline]
    pub fn is_empty(&self) -> bool {
        self.len == 0
    }
}

// Safety: PooledBuffer holds exclusive access to its block_index in `storage`.
unsafe impl Send for PooledBuffer {}
unsafe impl Sync for PooledBuffer {}

impl Drop for PooledBuffer {
    #[inline]
    fn drop(&mut self) {
        self.pool.release(self.block_index);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_buffer_pool_lifecycle() {
        let pool = BufferPool::new(1024, 4);
        assert_eq!(pool.available(), 4);

        let mut buf1 = pool.acquire().expect("acquire 1");
        assert_eq!(pool.available(), 3);
        buf1.copy_from(b"hello pool");
        assert_eq!(buf1.as_slice(), b"hello pool");

        let buf2 = pool.acquire().expect("acquire 2");
        assert_eq!(pool.available(), 2);

        drop(buf1);
        assert_eq!(pool.available(), 3);
        drop(buf2);
        assert_eq!(pool.available(), 4);
    }
}
