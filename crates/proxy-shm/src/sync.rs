use std::ops::{Deref, DerefMut};
use std::time::Duration;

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
/// Matches C++ `Proxy::Backend::Shm::ShmSyncBlock` layout:
/// - Linux: 64-byte futex word (`futexVal`).
/// - macOS / other POSIX: 192-byte process-shared `pthread_mutex_t` + `pthread_cond_t` + `signalSeq`.
#[cfg(target_os = "linux")]
#[repr(C, align(64))]
pub struct ShmSyncBlock {
    pub futex_val: CacheAligned<std::sync::atomic::AtomicU32>,
}

#[cfg(not(target_os = "linux"))]
#[repr(C, align(64))]
pub struct ShmSyncBlock {
    mutex: CacheAligned<libc::pthread_mutex_t>,
    cond: CacheAligned<libc::pthread_cond_t>,
    signal_seq: CacheAligned<u32>,
}

#[cfg(target_os = "linux")]
const _: () = assert!(std::mem::size_of::<ShmSyncBlock>() == 64);

#[cfg(not(target_os = "linux"))]
const _: () = assert!(std::mem::size_of::<ShmSyncBlock>() == 192);
#[cfg(not(target_os = "linux"))]
const _: () = assert!(std::mem::offset_of!(ShmSyncBlock, signal_seq) == 128);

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
        #[cfg(target_os = "linux")]
        {
            (*sync)
                .futex_val
                .store(0, std::sync::atomic::Ordering::Release);
        }
        #[cfg(not(target_os = "linux"))]
        {
            let mut ma: libc::pthread_mutexattr_t = std::mem::zeroed();
            libc::pthread_mutexattr_init(&mut ma);
            libc::pthread_mutexattr_setpshared(&mut ma, libc::PTHREAD_PROCESS_SHARED);
            libc::pthread_mutex_init(&mut (*sync).mutex.0, &ma);
            libc::pthread_mutexattr_destroy(&mut ma);

            let mut ca: libc::pthread_condattr_t = std::mem::zeroed();
            libc::pthread_condattr_init(&mut ca);
            libc::pthread_condattr_setpshared(&mut ca, libc::PTHREAD_PROCESS_SHARED);
            libc::pthread_cond_init(&mut (*sync).cond.0, &ca);
            libc::pthread_condattr_destroy(&mut ca);

            (*sync).signal_seq.0 = 0;
        }
    }

    /// Signals one waiting consumer or producer across process boundaries.
    ///
    /// # Safety
    /// `sync` must point to an initialized `ShmSyncBlock`.
    pub unsafe fn notify_one(sync: *mut ShmSyncBlock) {
        if sync.is_null() {
            return;
        }
        #[cfg(target_os = "linux")]
        {
            (*sync)
                .futex_val
                .fetch_add(1, std::sync::atomic::Ordering::Release);
            libc::syscall(
                libc::SYS_futex,
                &(*sync).futex_val as *const std::sync::atomic::AtomicU32,
                libc::FUTEX_WAKE,
                1i32,
                std::ptr::null::<libc::timespec>(),
                std::ptr::null::<u32>(),
                0i32,
            );
        }
        #[cfg(not(target_os = "linux"))]
        {
            libc::pthread_mutex_lock(&mut (*sync).mutex.0);
            (*sync).signal_seq.0 = (*sync).signal_seq.0.wrapping_add(1);
            libc::pthread_cond_signal(&mut (*sync).cond.0);
            libc::pthread_mutex_unlock(&mut (*sync).mutex.0);
        }
    }

    /// Waits for a notification signal or until `timeout` expires.
    ///
    /// # Safety
    /// `sync` must point to an initialized `ShmSyncBlock`.
    pub unsafe fn wait(sync: *mut ShmSyncBlock, timeout: Duration) -> bool {
        if sync.is_null() {
            return false;
        }
        #[cfg(target_os = "linux")]
        {
            let current = (*sync)
                .futex_val
                .load(std::sync::atomic::Ordering::Acquire);
            let ts = libc::timespec {
                tv_sec: timeout.as_secs() as libc::time_t,
                tv_nsec: timeout.subsec_nanos() as libc::c_long,
            };
            let res = libc::syscall(
                libc::SYS_futex,
                &(*sync).futex_val as *const std::sync::atomic::AtomicU32,
                libc::FUTEX_WAIT,
                current,
                &ts as *const libc::timespec,
                std::ptr::null::<u32>(),
                0i32,
            );
            res == 0
        }
        #[cfg(not(target_os = "linux"))]
        {
            libc::pthread_mutex_lock(&mut (*sync).mutex.0);
            let expected = (*sync).signal_seq.0;

            let mut now: libc::timespec = std::mem::zeroed();
            libc::clock_gettime(libc::CLOCK_REALTIME, &mut now);

            let total_ns = (now.tv_nsec as u128) + timeout.as_nanos();
            let abstime = libc::timespec {
                tv_sec: now.tv_sec + (total_ns / 1_000_000_000) as libc::time_t,
                tv_nsec: (total_ns % 1_000_000_000) as libc::c_long,
            };

            while (*sync).signal_seq.0 == expected {
                let r = libc::pthread_cond_timedwait(&mut (*sync).cond.0, &mut (*sync).mutex.0, &abstime);
                if r != 0 {
                    break;
                }
            }
            let signaled = (*sync).signal_seq.0 != expected;
            libc::pthread_mutex_unlock(&mut (*sync).mutex.0);
            signaled
        }
    }
}
