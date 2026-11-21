//! High-performance fixed-block lock-free buffer pool.
//!
//! Pre-allocates `block_count` fixed-size buffers (default: 4096 blocks * 64 KB) backed by
//! a lock-free bounded `crossbeam_channel`. Pure safe Rust with zero `unsafe`.

use crossbeam_channel::{bounded, Receiver, Sender};
use std::sync::Arc;

pub const DEFAULT_BLOCK_SIZE: usize = 65536;
pub const DEFAULT_BLOCK_COUNT: usize = 4096;

struct PoolInner {
    block_size: usize,
    block_count: usize,
    tx: Sender<Box<[u8]>>,
    rx: Receiver<Box<[u8]>>,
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
        let (tx, rx) = bounded(block_count.max(1));
        for _ in 0..block_count {
            let block = vec![0u8; block_size].into_boxed_slice();
            let _ = tx.try_send(block);
        }

        Self {
            inner: Arc::new(PoolInner {
                block_size,
                block_count,
                tx,
                rx,
            }),
        }
    }

    /// Acquires a pooled RAII buffer. Returns `None` if the pool is exhausted.
    #[inline]
    pub fn acquire(&self) -> Option<PooledBuffer> {
        let data = self.inner.rx.try_recv().ok()?;
        Some(PooledBuffer {
            pool: self.inner.clone(),
            data: Some(data),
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
        self.inner.rx.len()
    }
}

/// RAII handle to a buffer block loaned from `BufferPool`.
///
/// Automatically returns the block to the pool when dropped.
pub struct PooledBuffer {
    pool: Arc<PoolInner>,
    data: Option<Box<[u8]>>,
    len: usize,
}

impl PooledBuffer {
    #[inline]
    pub fn copy_from(&mut self, src: &[u8]) {
        let buf = self.data.as_mut().expect("PooledBuffer active until Drop");
        let max_len = src.len().min(buf.len());
        buf[..max_len].copy_from_slice(&src[..max_len]);
        self.len = max_len;
    }

    #[inline]
    pub fn as_slice(&self) -> &[u8] {
        let buf = self.data.as_ref().expect("PooledBuffer active until Drop");
        &buf[..self.len]
    }

    #[inline]
    pub fn as_mut_slice(&mut self) -> &mut [u8] {
        self.data.as_mut().expect("PooledBuffer active until Drop")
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

impl Drop for PooledBuffer {
    #[inline]
    fn drop(&mut self) {
        if let Some(data) = self.data.take() {
            let _ = self.pool.tx.try_send(data);
        }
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
