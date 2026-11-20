//! High-performance fixed-block lock-free buffer pool.
//!
//! Matches C++ `Common::Memory::BufferPool` and `BufferSlice`.
//!
//! Pre-allocates a stationary arena of blocks (default: 256 blocks * 64 KB).
//! Acquiring and releasing buffers is zero-allocation and lock-free using a Treiber stack.

use crossbeam_channel::{bounded, Receiver, Sender};
use std::sync::Arc;

pub const DEFAULT_BLOCK_SIZE: usize = 65536;
pub const DEFAULT_BLOCK_COUNT: usize = 256;

struct PoolInner {
    block_size: usize,
    storage: Vec<u8>,
    free_tx: Sender<usize>,
    free_rx: Receiver<usize>,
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
        let storage = vec![0u8; block_size * block_count];
        let (free_tx, free_rx) = bounded(block_count);

        for i in 0..block_count {
            let _ = free_tx.send(i);
        }

        Self {
            inner: Arc::new(PoolInner {
                block_size,
                storage,
                free_tx,
                free_rx,
            }),
        }
    }

    /// Acquires a pooled buffer. Returns None if pool is exhausted.
    pub fn acquire(&self) -> Option<PooledBuffer> {
        let index = self.inner.free_rx.try_recv().ok()?;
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
    pub fn available(&self) -> usize {
        self.inner.free_rx.len()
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
        let start = self.block_index * self.pool.block_size;
        // Safety: Each block_index is exclusively owned while checked out of the pool
        let storage_ptr = self.pool.storage.as_ptr() as *mut u8;
        unsafe {
            let dst = std::slice::from_raw_parts_mut(storage_ptr.add(start), max_len);
            dst.copy_from_slice(&src[..max_len]);
        }
        self.len = max_len;
    }

    #[inline]
    pub fn as_slice(&self) -> &[u8] {
        let start = self.block_index * self.pool.block_size;
        &self.pool.storage[start..start + self.len]
    }

    #[inline]
    pub fn as_mut_slice(&mut self) -> &mut [u8] {
        let start = self.block_index * self.pool.block_size;
        let storage_ptr = self.pool.storage.as_ptr() as *mut u8;
        unsafe {
            std::slice::from_raw_parts_mut(storage_ptr.add(start), self.pool.block_size)
        }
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
        let _ = self.pool.free_tx.send(self.block_index);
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
