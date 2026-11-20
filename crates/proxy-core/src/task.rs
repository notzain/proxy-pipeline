//! High-performance representation of a message task passed to background thread pool workers.
//!
//! Matches C++ `Core::Threading::MessageTask`.
//!
//! Utilizes small buffer optimization (SBO) with a cache-friendly inline buffer (256 bytes)
//! for small frames, a zero-copy pooled buffer slice for larger frames, or an externally owned
//! leased view for shared-memory / vendor SDK messages.
//!
//! Completely eliminates heap allocations on the hot multi-threaded dispatch path.

use crate::envelope::PayloadFormat;
use crate::lease::Lease;
use crate::pool::PooledBuffer;

pub const TASK_INLINE_CAPACITY: usize = 256;

/// Storage model for a `MessageTask` payload.
#[allow(clippy::large_enum_variant)]
pub enum TaskPayload {
    /// Small Buffer Optimization (SBO): packets <= 256 bytes live inline inside the task struct.
    Inline {
        bytes: [u8; TASK_INLINE_CAPACITY],
        len: usize,
    },
    /// Zero-copy externally owned memory from an active Lease (SHM, Vendor SDK).
    Leased {
        ptr: *const u8,
        len: usize,
    },
    /// Pooled memory from a stationary pre-allocated `BufferPool`.
    Pooled(PooledBuffer),
    /// Heap fallback for rare edge cases when pool is temporarily exhausted.
    Heap(Vec<u8>),
}

// Safety: Leased pointer is guaranteed valid and pinned by the active Lease until settled.
unsafe impl Send for TaskPayload {}
unsafe impl Sync for TaskPayload {}

/// Self-contained message task queued to worker threads.
pub struct MessageTask {
    channel_name: String,
    payload: TaskPayload,
    pub lease: Lease,
}

impl MessageTask {
    /// Constructs an SBO inline task if payload <= 256 bytes.
    #[inline]
    pub fn new_inline(channel_name: String, src: &[u8]) -> Self {
        let mut bytes = [0u8; TASK_INLINE_CAPACITY];
        let len = src.len().min(TASK_INLINE_CAPACITY);
        bytes[..len].copy_from_slice(&src[..len]);
        Self {
            channel_name,
            payload: TaskPayload::Inline { bytes, len },
            lease: Lease::empty(),
        }
    }

    /// Constructs a zero-copy leased task wrapping externally owned memory and its Lease.
    #[inline]
    pub fn new_leased(channel_name: String, ptr: *const u8, len: usize, lease: Lease) -> Self {
        Self {
            channel_name,
            payload: TaskPayload::Leased { ptr, len },
            lease,
        }
    }

    /// Constructs a pooled task using a borrowed slice from `BufferPool`.
    #[inline]
    pub fn new_pooled(channel_name: String, buffer: PooledBuffer) -> Self {
        Self {
            channel_name,
            payload: TaskPayload::Pooled(buffer),
            lease: Lease::empty(),
        }
    }

    /// Constructs a heap fallback task.
    #[inline]
    pub fn new_heap(channel_name: String, data: Vec<u8>) -> Self {
        Self {
            channel_name,
            payload: TaskPayload::Heap(data),
            lease: Lease::empty(),
        }
    }

    /// Attaches an ownership lease to this task (chainable builder).
    #[inline]
    pub fn with_lease(mut self, lease: Lease) -> Self {
        self.lease = lease;
        self
    }

    #[inline]
    pub fn channel_name(&self) -> &str {
        &self.channel_name
    }

    /// Returns how `payload_slice()` must be interpreted (`Raw` for leased views, `Enveloped` otherwise).
    #[inline]
    pub fn format(&self) -> PayloadFormat {
        match &self.payload {
            TaskPayload::Leased { .. } => PayloadFormat::Raw,
            TaskPayload::Inline { .. } | TaskPayload::Pooled(_) | TaskPayload::Heap(_) => {
                PayloadFormat::Enveloped
            }
        }
    }

    #[inline]
    pub fn payload_slice(&self) -> &[u8] {
        match &self.payload {
            TaskPayload::Inline { bytes, len } => &bytes[..*len],
            TaskPayload::Leased { ptr, len } => unsafe {
                std::slice::from_raw_parts(*ptr, *len)
            },
            TaskPayload::Pooled(buf) => buf.as_slice(),
            TaskPayload::Heap(vec) => vec.as_slice(),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_task_inline_sbo() {
        let task = MessageTask::new_inline("test_ch".to_string(), b"small payload");
        assert_eq!(task.channel_name(), "test_ch");
        assert_eq!(task.payload_slice(), b"small payload");
    }
}
