use std::ops::{Deref, DerefMut};
use std::sync::atomic::{fence, AtomicU32, Ordering};
use std::time::{Duration, Instant};

/// 64-byte cache-line-aligned wrapper matching C++ `alignas(64)` fields in shared memory.
#[repr(C, align(64))]
pub struct CacheAligned<T>(pub T);

impl<T> Deref for CacheAligned<T> {
    type Target = T;

    #[inline]
    fn deref(&self) -> &Self::Target {
        &self.0
    }
}

impl<T> DerefMut for CacheAligned<T> {
    #[inline]
    fn deref_mut(&mut self) -> &mut Self::Target {
        &mut self.0
    }
}

/// Cross-process signaling control block residing in shared memory.
///
/// Matches C++ `Proxy::Backend::Shm::ShmSyncBlock` layout (v6):
/// Two cache-line-isolated 32-bit atomics (`sequence` and `waiters`) with identical
/// 128-byte layout across Linux and macOS/POSIX.
#[repr(C, align(64))]
pub struct ShmSyncBlock {
    pub sequence: CacheAligned<AtomicU32>,
    pub waiters: CacheAligned<AtomicU32>,
}

const _: () = assert!(std::mem::size_of::<ShmSyncBlock>() == 128);
const _: () = assert!(std::mem::offset_of!(ShmSyncBlock, sequence) == 0);
const _: () = assert!(std::mem::offset_of!(ShmSyncBlock, waiters) == 64);

/// Cross-process kernel-bypass notifier and event waiter matching C++ `ShmSignaler`.
pub struct ShmSignaler;

impl ShmSignaler {
    /// Initializes a process-shared sync block in newly created shared memory.
    ///
    /// # Safety
    /// `sync` must point to valid, aligned, writable shared memory.
    pub unsafe fn init(sync: *mut ShmSyncBlock) {
        if sync.is_null() {
            return;
        }
        (*sync).sequence.store(0, Ordering::Release);
        (*sync).waiters.store(0, Ordering::Release);
    }

    /// Advances `sequence` and wakes one waiting peer across process boundaries.
    ///
    /// # Safety
    /// `sync` must point to an initialized `ShmSyncBlock`.
    pub unsafe fn notify_one(sync: *mut ShmSyncBlock) {
        if sync.is_null() {
            return;
        }
        (*sync).sequence.fetch_add(1, Ordering::Release);
        #[cfg(target_os = "linux")]
        {
            libc::syscall(
                libc::SYS_futex,
                &(*sync).sequence.0 as *const AtomicU32,
                libc::FUTEX_WAKE,
                1i32,
                std::ptr::null::<libc::timespec>(),
                std::ptr::null::<u32>(),
                0i32,
            );
        }
    }

    /// Advances `sequence` and wakes all waiting peers across process boundaries.
    ///
    /// # Safety
    /// `sync` must point to an initialized `ShmSyncBlock`.
    pub unsafe fn notify_all(sync: *mut ShmSyncBlock) {
        if sync.is_null() {
            return;
        }
        (*sync).sequence.fetch_add(1, Ordering::Release);
        #[cfg(target_os = "linux")]
        {
            libc::syscall(
                libc::SYS_futex,
                &(*sync).sequence.0 as *const AtomicU32,
                libc::FUTEX_WAKE,
                i32::MAX,
                std::ptr::null::<libc::timespec>(),
                std::ptr::null::<u32>(),
                0i32,
            );
        }
    }

    /// Signals one waiting peer only if at least one waiter is currently registered.
    ///
    /// # Safety
    /// `sync` must point to an initialized `ShmSyncBlock`.
    pub unsafe fn notify_one_if_waiting(sync: *mut ShmSyncBlock) {
        if sync.is_null() {
            return;
        }
        fence(Ordering::SeqCst);
        if (*sync).waiters.load(Ordering::Relaxed) > 0 {
            Self::notify_one(sync);
        }
    }

    /// Captures the current signal sequence before re-checking a wait condition.
    ///
    /// # Safety
    /// `sync` must point to an initialized `ShmSyncBlock` or be null.
    pub unsafe fn prepare_wait(sync: *const ShmSyncBlock) -> u32 {
        if sync.is_null() {
            return 0;
        }
        (*sync).sequence.load(Ordering::Acquire)
    }

    /// Waits for `sequence` to change from `expected_seq` or until `timeout` expires.
    ///
    /// # Safety
    /// `sync` must point to an initialized `ShmSyncBlock`.
    pub unsafe fn wait_from(sync: *mut ShmSyncBlock, expected_seq: u32, timeout: Duration) -> bool {
        if sync.is_null() {
            return false;
        }
        if (*sync).sequence.load(Ordering::Acquire) != expected_seq {
            return true;
        }
        if timeout.is_zero() {
            return false;
        }

        #[cfg(target_os = "linux")]
        {
            let ts = libc::timespec {
                tv_sec: timeout.as_secs() as libc::time_t,
                tv_nsec: timeout.subsec_nanos() as libc::c_long,
            };
            libc::syscall(
                libc::SYS_futex,
                &(*sync).sequence.0 as *const AtomicU32,
                libc::FUTEX_WAIT,
                expected_seq,
                &ts as *const libc::timespec,
                std::ptr::null::<u32>(),
                0i32,
            );
            (*sync).sequence.load(Ordering::Acquire) != expected_seq
        }
        #[cfg(not(target_os = "linux"))]
        {
            let deadline = Instant::now() + timeout;
            for _ in 0..32 {
                if (*sync).sequence.load(Ordering::Acquire) != expected_seq {
                    return true;
                }
                std::hint::spin_loop();
            }

            let mut sleep_us = Duration::from_micros(50);
            let max_sleep_us = Duration::from_micros(500);

            while (*sync).sequence.load(Ordering::Acquire) == expected_seq {
                let now = Instant::now();
                if now >= deadline {
                    return false;
                }
                let remaining = deadline - now;
                std::thread::sleep(sleep_us.min(remaining));
                if sleep_us < max_sleep_us {
                    sleep_us = (sleep_us * 2).min(max_sleep_us);
                }
            }
            true
        }
    }

    /// Waits for a notification signal or until `timeout` expires.
    ///
    /// # Safety
    /// `sync` must point to an initialized `ShmSyncBlock`.
    pub unsafe fn wait(sync: *mut ShmSyncBlock, timeout: Duration) -> bool {
        Self::wait_from(sync, Self::prepare_wait(sync), timeout)
    }

    /// Waits until `ready` returns true or `timeout` expires, managing waiter registration
    /// and sequence-checked sleep to prevent lost wakeups.
    ///
    /// # Safety
    /// `sync` must point to an initialized `ShmSyncBlock` or be null.
    pub unsafe fn wait_until<F: FnMut() -> bool>(
        sync: *mut ShmSyncBlock,
        mut ready: F,
        timeout: Duration,
    ) -> bool {
        if ready() {
            return true;
        }
        if sync.is_null() {
            return false;
        }
        let seq = Self::prepare_wait(sync);
        (*sync).waiters.fetch_add(1, Ordering::SeqCst);
        let ok = if ready() {
            true
        } else {
            Self::wait_from(sync, seq, timeout);
            ready()
        };
        (*sync).waiters.fetch_sub(1, Ordering::Release);
        ok
    }
}
