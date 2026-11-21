use crate::sync::{ShmSignaler, ShmSyncBlock};
use memmap2::{MmapMut, MmapOptions};
use proxy_core::channel::{ChannelError, ChannelSendStatus, InputChannel, OutputChannel};
use proxy_core::envelope::PayloadFormat;
use proxy_core::frame::IngressFrame;
use proxy_core::lease::{Lease, Settlement};
use std::cell::UnsafeCell;
use std::ffi::c_void;
use std::fs::{File, OpenOptions};
use std::io::IoSlice;
use std::os::fd::AsRawFd;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::{Duration, Instant};
use tracing::info;

pub const SHM_MAGIC: u32 = 0x5052_5859; // 'PRXY'
pub const SHM_VERSION: u32 = 3;
pub const DEFAULT_CAPACITY: usize = 1024;
pub const SLOT_PAYLOAD_SIZE: usize = 1976;
pub const SLOT_SIZE: usize = 2048;
pub const HEADER_SIZE: usize = std::mem::size_of::<RawShmHeader>();

/// Control block matching C++ `ShmHeader` (v3).
#[repr(C, align(64))]
pub struct RawShmHeader {
    pub magic: u32,
    pub version: u32,
    pub capacity: u32,
    pub slot_payload_size: u32,
    _reserved1: [u8; 48],
    pub write_index: AtomicU64,
    _reserved2: [u8; 56],
    pub read_index: AtomicU64,
    _reserved3: [u8; 56],
    pub not_empty_sync: ShmSyncBlock,
    pub not_full_sync: ShmSyncBlock,
}

#[cfg(not(target_os = "linux"))]
const _: () = assert!(std::mem::size_of::<RawShmHeader>() == 576);

#[cfg(target_os = "linux")]
const _: () = assert!(std::mem::size_of::<RawShmHeader>() == 320);

struct FileLock {
    fd: std::os::fd::RawFd,
}

impl FileLock {
    fn lock_exclusive(file: &File) -> Result<Self, ChannelError> {
        let fd = file.as_raw_fd();
        let rc = unsafe { libc::flock(fd, libc::LOCK_EX) };
        if rc != 0 {
            return Err(ChannelError::Io(std::io::Error::last_os_error()));
        }
        Ok(Self { fd })
    }
}

impl Drop for FileLock {
    fn drop(&mut self) {
        unsafe {
            libc::flock(self.fd, libc::LOCK_UN);
        }
    }
}

#[repr(C)]
struct ShmSlotLease {
    not_full_sync: *mut ShmSyncBlock,
    slot_base: *mut u8,
    release_sequence: u64,
    notify_not_full: bool,
}

unsafe impl Send for ShmSlotLease {}
unsafe impl Sync for ShmSlotLease {}

impl ShmSlotLease {
    unsafe extern "C" fn settle(context: *mut c_void, _outcome: Settlement) {
        if context.is_null() {
            return;
        }
        let lease = &*(context as *const ShmSlotLease);
        if lease.slot_base.is_null() {
            return;
        }
        (*(lease.slot_base as *const AtomicU64)).store(lease.release_sequence, Ordering::Release);
        if lease.notify_not_full && !lease.not_full_sync.is_null() {
            ShmSignaler::notify_one(lease.not_full_sync);
        }
    }
}

pub struct ShmRingBuffer {
    pub path: PathBuf,
    _file: File,
    mmap: MmapMut,
    capacity: usize,
    slot_leases: Box<[UnsafeCell<ShmSlotLease>]>,
}

// Safety: `slot_leases` entries are exclusively owned while a slot is claimed and before settlement.
unsafe impl Send for ShmRingBuffer {}
unsafe impl Sync for ShmRingBuffer {}

impl ShmRingBuffer {
    pub fn open_or_create<P: AsRef<Path>>(path: P, capacity: usize) -> Result<Self, ChannelError> {
        let path = path.as_ref().to_path_buf();
        let file_size = HEADER_SIZE + (capacity * SLOT_SIZE);

        if let Some(parent) = path.parent() {
            let _ = std::fs::create_dir_all(parent);
        }

        let (file, is_new) = match OpenOptions::new()
            .read(true)
            .write(true)
            .create_new(true)
            .open(&path)
        {
            Ok(f) => (f, true),
            Err(e) if e.kind() == std::io::ErrorKind::AlreadyExists => {
                let f = OpenOptions::new().read(true).write(true).open(&path)?;
                (f, false)
            }
            Err(e) => return Err(ChannelError::Io(e)),
        };

        let _lock = FileLock::lock_exclusive(&file)?;

        unsafe {
            if libc::fchmod(file.as_raw_fd(), libc::S_IRUSR | libc::S_IWUSR) != 0 {
                return Err(ChannelError::Io(std::io::Error::last_os_error()));
            }
        }

        if is_new {
            file.set_len(file_size as u64)?;
        } else {
            let expected_min = HEADER_SIZE as u64;
            if file.metadata()?.len() < expected_min {
                return Err(ChannelError::Io(std::io::Error::new(
                    std::io::ErrorKind::InvalidData,
                    "SHM file smaller than header",
                )));
            }
        }

        let mut mmap = unsafe { MmapOptions::new().map_mut(&file)? };

        let actual_capacity = if is_new {
            // Initialize slots, sync blocks, and metadata before releasing flock.
            for i in 0..capacity {
                unsafe {
                    let slot_base = mmap.as_mut_ptr().add(HEADER_SIZE + (i * SLOT_SIZE));
                    let seq_ptr = slot_base as *mut AtomicU64;
                    (*seq_ptr).store(i as u64, Ordering::Release);
                    let len_ptr = slot_base.add(8) as *mut u32;
                    *len_ptr = 0;
                }
            }
            let header = unsafe { &mut *(mmap.as_mut_ptr() as *mut RawShmHeader) };
            header.version = SHM_VERSION;
            header.capacity = capacity as u32;
            header.slot_payload_size = SLOT_PAYLOAD_SIZE as u32;
            header.write_index.store(0, Ordering::Release);
            header.read_index.store(0, Ordering::Release);
            unsafe {
                ShmSignaler::init(&mut header.not_empty_sync);
                ShmSignaler::init(&mut header.not_full_sync);
            }
            std::sync::atomic::fence(Ordering::Release);
            header.magic = SHM_MAGIC;
            capacity
        } else {
            let header = unsafe { &*(mmap.as_ptr() as *const RawShmHeader) };
            if header.magic != SHM_MAGIC {
                return Err(ChannelError::Io(std::io::Error::new(
                    std::io::ErrorKind::InvalidData,
                    format!("Invalid SHM magic: 0x{:08x}", header.magic),
                )));
            }
            if header.version != SHM_VERSION {
                return Err(ChannelError::Io(std::io::Error::new(
                    std::io::ErrorKind::InvalidData,
                    format!("Unsupported SHM version: {}", header.version),
                )));
            }
            let cap = header.capacity as usize;
            if cap == 0 || !cap.is_power_of_two() || header.slot_payload_size != SLOT_PAYLOAD_SIZE as u32 {
                return Err(ChannelError::Io(std::io::Error::new(
                    std::io::ErrorKind::InvalidData,
                    "Invalid SHM ring geometry",
                )));
            }
            cap
        };

        let mut slot_leases_vec = Vec::with_capacity(actual_capacity);
        for _ in 0..actual_capacity {
            slot_leases_vec.push(UnsafeCell::new(ShmSlotLease {
                not_full_sync: std::ptr::null_mut(),
                slot_base: std::ptr::null_mut(),
                release_sequence: 0,
                notify_not_full: false,
            }));
        }

        info!(path = %path.display(), capacity = actual_capacity, file_size, "Mapped SHM ringbuffer");

        Ok(Self {
            path,
            _file: file,
            mmap,
            capacity: actual_capacity,
            slot_leases: slot_leases_vec.into_boxed_slice(),
        })
    }

    #[inline]
    fn header(&self) -> &RawShmHeader {
        unsafe { &*(self.mmap.as_ptr() as *const RawShmHeader) }
    }

    #[inline]
    pub fn not_empty_sync(&self) -> *mut ShmSyncBlock {
        unsafe {
            let hdr = self.mmap.as_ptr() as *mut RawShmHeader;
            std::ptr::addr_of_mut!((*hdr).not_empty_sync)
        }
    }

    #[inline]
    pub fn not_full_sync(&self) -> *mut ShmSyncBlock {
        unsafe {
            let hdr = self.mmap.as_ptr() as *mut RawShmHeader;
            std::ptr::addr_of_mut!((*hdr).not_full_sync)
        }
    }

    #[inline]
    fn slot_ptr(&self, slot_idx: usize) -> *mut u8 {
        unsafe { self.mmap.as_ptr().add(HEADER_SIZE + (slot_idx * SLOT_SIZE)) as *mut u8 }
    }

    pub fn push(&self, data: &[u8]) -> Result<usize, ChannelError> {
        self.push_with_state(data, None)
    }

    pub fn push_with_state(
        &self,
        data: &[u8],
        mut was_empty: Option<&mut bool>,
    ) -> Result<usize, ChannelError> {
        if data.len() > SLOT_PAYLOAD_SIZE {
            return Err(ChannelError::BufferTooSmall {
                capacity: SLOT_PAYLOAD_SIZE,
                needed: data.len(),
            });
        }

        let mask = (self.capacity - 1) as u64;
        let header = self.header();
        let mut pos = header.write_index.load(Ordering::Relaxed);

        loop {
            let slot_idx = (pos & mask) as usize;
            let slot_base = self.slot_ptr(slot_idx);
            let seq = unsafe { (*(slot_base as *const AtomicU64)).load(Ordering::Acquire) };
            let diff = (seq as i64) - (pos as i64);

            if diff == 0 {
                if header
                    .write_index
                    .compare_exchange_weak(pos, pos + 1, Ordering::AcqRel, Ordering::Relaxed)
                    .is_ok()
                {
                    if let Some(ref mut empty_flag) = was_empty {
                        let r = header.read_index.load(Ordering::Relaxed);
                        **empty_flag = pos == r;
                    }
                    unsafe {
                        let len_ptr = slot_base.add(8) as *mut u32;
                        *len_ptr = data.len() as u32;
                        let payload_ptr = slot_base.add(12);
                        std::ptr::copy_nonoverlapping(data.as_ptr(), payload_ptr, data.len());
                        (*(slot_base as *const AtomicU64)).store(pos + 1, Ordering::Release);
                    }
                    return Ok(data.len());
                }
            } else if diff < 0 {
                return Err(ChannelError::Timeout);
            } else {
                pos = header.write_index.load(Ordering::Relaxed);
            }
        }
    }

    pub fn push_vectored(&self, bufs: &[IoSlice<'_>]) -> Result<usize, ChannelError> {
        self.push_vectored_with_state(bufs, None)
    }

    pub fn push_vectored_with_state(
        &self,
        bufs: &[IoSlice<'_>],
        mut was_empty: Option<&mut bool>,
    ) -> Result<usize, ChannelError> {
        let total_len: usize = bufs.iter().map(|b| b.len()).sum();
        if total_len > SLOT_PAYLOAD_SIZE {
            return Err(ChannelError::BufferTooSmall {
                capacity: SLOT_PAYLOAD_SIZE,
                needed: total_len,
            });
        }

        let mask = (self.capacity - 1) as u64;
        let header = self.header();
        let mut pos = header.write_index.load(Ordering::Relaxed);

        loop {
            let slot_idx = (pos & mask) as usize;
            let slot_base = self.slot_ptr(slot_idx);
            let seq = unsafe { (*(slot_base as *const AtomicU64)).load(Ordering::Acquire) };
            let diff = (seq as i64) - (pos as i64);

            if diff == 0 {
                if header
                    .write_index
                    .compare_exchange_weak(pos, pos + 1, Ordering::AcqRel, Ordering::Relaxed)
                    .is_ok()
                {
                    if let Some(ref mut empty_flag) = was_empty {
                        let r = header.read_index.load(Ordering::Relaxed);
                        **empty_flag = pos == r;
                    }
                    unsafe {
                        let len_ptr = slot_base.add(8) as *mut u32;
                        *len_ptr = total_len as u32;
                        let mut dst = slot_base.add(12);
                        for b in bufs {
                            let n = b.len();
                            if n > 0 {
                                std::ptr::copy_nonoverlapping(b.as_ptr(), dst, n);
                                dst = dst.add(n);
                            }
                        }
                        (*(slot_base as *const AtomicU64)).store(pos + 1, Ordering::Release);
                    }
                    return Ok(total_len);
                }
            } else if diff < 0 {
                return Err(ChannelError::Timeout);
            } else {
                pos = header.write_index.load(Ordering::Relaxed);
            }
        }
    }

    pub fn push_batch(&self, frames: &[&[u8]]) -> Result<usize, ChannelError> {
        self.push_batch_with_state(frames, None)
    }

    pub fn push_batch_with_state(
        &self,
        frames: &[&[u8]],
        mut was_empty: Option<&mut bool>,
    ) -> Result<usize, ChannelError> {
        if frames.is_empty() {
            return Ok(0);
        }

        let mask = (self.capacity - 1) as u64;
        let header = self.header();
        let mut pos = header.write_index.load(Ordering::Relaxed);

        loop {
            let mut avail = 0usize;
            for (k, frame) in frames.iter().enumerate() {
                if frame.len() > SLOT_PAYLOAD_SIZE {
                    if avail > 0 {
                        break;
                    }
                    return Err(ChannelError::BufferTooSmall {
                        capacity: SLOT_PAYLOAD_SIZE,
                        needed: frame.len(),
                    });
                }
                let p = pos + k as u64;
                let slot_idx = (p & mask) as usize;
                let slot_base = self.slot_ptr(slot_idx);
                let seq = unsafe { (*(slot_base as *const AtomicU64)).load(Ordering::Acquire) };
                let diff = (seq as i64) - (p as i64);
                if diff == 0 {
                    avail += 1;
                } else {
                    break;
                }
            }

            if avail == 0 {
                let slot_idx = (pos & mask) as usize;
                let slot_base = self.slot_ptr(slot_idx);
                let seq = unsafe { (*(slot_base as *const AtomicU64)).load(Ordering::Acquire) };
                let diff = (seq as i64) - (pos as i64);
                if diff < 0 {
                    return Err(ChannelError::Timeout);
                }
                pos = header.write_index.load(Ordering::Relaxed);
                continue;
            }

            if header
                .write_index
                .compare_exchange_weak(
                    pos,
                    pos + avail as u64,
                    Ordering::AcqRel,
                    Ordering::Relaxed,
                )
                .is_ok()
            {
                if let Some(ref mut empty_flag) = was_empty {
                    let r = header.read_index.load(Ordering::Relaxed);
                    **empty_flag = pos == r;
                }
                for (k, frame) in frames[..avail].iter().enumerate() {
                    let p = pos + k as u64;
                    let slot_idx = (p & mask) as usize;
                    let slot_base = self.slot_ptr(slot_idx);
                    unsafe {
                        let len_ptr = slot_base.add(8) as *mut u32;
                        *len_ptr = frame.len() as u32;
                        let payload_ptr = slot_base.add(12);
                        std::ptr::copy_nonoverlapping(frame.as_ptr(), payload_ptr, frame.len());
                        (*(slot_base as *const AtomicU64)).store(p + 1, Ordering::Release);
                    }
                }
                return Ok(avail);
            }
            pos = header.write_index.load(Ordering::Relaxed);
        }
    }

    pub fn pop(&mut self, buffer: &mut [u8]) -> Result<Option<usize>, ChannelError> {
        self.pop_with_state(buffer, None)
    }

    pub fn pop_with_state(
        &mut self,
        buffer: &mut [u8],
        mut was_full: Option<&mut bool>,
    ) -> Result<Option<usize>, ChannelError> {
        let mask = (self.capacity - 1) as u64;
        let header = self.header();
        let mut pos = header.read_index.load(Ordering::Relaxed);

        loop {
            let slot_idx = (pos & mask) as usize;
            let slot_base = self.slot_ptr(slot_idx);
            let seq = unsafe { (*(slot_base as *const AtomicU64)).load(Ordering::Acquire) };
            let diff = (seq as i64) - ((pos + 1) as i64);

            if diff == 0 {
                if header
                    .read_index
                    .compare_exchange_weak(pos, pos + 1, Ordering::AcqRel, Ordering::Relaxed)
                    .is_ok()
                {
                    if let Some(ref mut full_flag) = was_full {
                        let w = header.write_index.load(Ordering::Relaxed);
                        **full_flag = w.saturating_sub(pos) >= self.capacity as u64;
                    }
                    let len = unsafe {
                        let len_ptr = slot_base.add(8) as *const u32;
                        *len_ptr as usize
                    };

                    if buffer.len() < len || len > SLOT_PAYLOAD_SIZE {
                        unsafe {
                            (*(slot_base as *const AtomicU64))
                                .store(pos + (self.capacity as u64), Ordering::Release);
                        }
                        return Err(ChannelError::BufferTooSmall {
                            capacity: buffer.len().min(SLOT_PAYLOAD_SIZE),
                            needed: len,
                        });
                    }

                    if len > 0 {
                        unsafe {
                            let payload_ptr = slot_base.add(12);
                            std::ptr::copy_nonoverlapping(payload_ptr, buffer.as_mut_ptr(), len);
                        }
                    }

                    unsafe {
                        (*(slot_base as *const AtomicU64)).store(pos + (self.capacity as u64), Ordering::Release);
                    }
                    return Ok(Some(len));
                }
            } else if diff < 0 {
                return Ok(None);
            } else {
                pos = header.read_index.load(Ordering::Relaxed);
            }
        }
    }

    /// Zero-copy leased pop: claims the next SHM slot and attaches a `Lease` to `frame`
    /// pointing directly into the mmap'd slot payload without copying.
    pub fn pop_frame(&mut self, frame: &mut IngressFrame) -> Result<Option<usize>, ChannelError> {
        frame.reset();
        let mask = (self.capacity - 1) as u64;
        let header = self.header();
        let mut pos = header.read_index.load(Ordering::Relaxed);

        loop {
            let slot_idx = (pos & mask) as usize;
            let slot_base = self.slot_ptr(slot_idx);
            let seq = unsafe { (*(slot_base as *const AtomicU64)).load(Ordering::Acquire) };
            let diff = (seq as i64) - ((pos + 1) as i64);

            if diff == 0 {
                if header
                    .read_index
                    .compare_exchange_weak(pos, pos + 1, Ordering::AcqRel, Ordering::Relaxed)
                    .is_ok()
                {
                    let w = header.write_index.load(Ordering::Relaxed);
                    let was_full = w.saturating_sub(pos) >= self.capacity as u64;
                    let len = unsafe {
                        let len_ptr = slot_base.add(8) as *const u32;
                        *len_ptr as usize
                    };

                    if len > SLOT_PAYLOAD_SIZE {
                        unsafe {
                            (*(slot_base as *const AtomicU64))
                                .store(pos + (self.capacity as u64), Ordering::Release);
                        }
                        if was_full {
                            unsafe { ShmSignaler::notify_one(self.not_full_sync()) };
                        }
                        return Err(ChannelError::BufferTooSmall {
                            capacity: SLOT_PAYLOAD_SIZE,
                            needed: len,
                        });
                    }

                    let not_full = self.not_full_sync();
                    let lease_ptr = self.slot_leases[slot_idx].get();
                    unsafe {
                        (*lease_ptr).not_full_sync = not_full;
                        (*lease_ptr).slot_base = slot_base;
                        (*lease_ptr).release_sequence = pos + (self.capacity as u64);
                        (*lease_ptr).notify_not_full = was_full;

                        let payload_ptr = slot_base.add(12) as *const u8;
                        let lease = Lease::from_raw(
                            lease_ptr as *mut c_void,
                            ShmSlotLease::settle,
                            None,
                        );
                        frame.assign_raw_parts(payload_ptr, len, lease, PayloadFormat::Enveloped);
                    }
                    return Ok(Some(len));
                }
            } else if diff < 0 {
                return Ok(None);
            } else {
                pos = header.read_index.load(Ordering::Relaxed);
            }
        }
    }
}

pub struct ShmInputChannel {
    name: String,
    ring: ShmRingBuffer,
}

impl ShmInputChannel {
    pub fn open<P: AsRef<Path>>(name: impl Into<String>, path: P) -> Result<Self, ChannelError> {
        Self::open_with_capacity(name, path, DEFAULT_CAPACITY)
    }

    pub fn open_with_capacity<P: AsRef<Path>>(
        name: impl Into<String>,
        path: P,
        capacity: usize,
    ) -> Result<Self, ChannelError> {
        let ring = ShmRingBuffer::open_or_create(path, capacity)?;
        Ok(Self {
            name: name.into(),
            ring,
        })
    }
}

impl InputChannel for ShmInputChannel {
    fn name(&self) -> &str {
        &self.name
    }

    fn receive_batch(
        &mut self,
        frames: &mut [IngressFrame],
        timeout: Option<Duration>,
    ) -> Result<usize, ChannelError> {
        let max_count = frames.len();
        if max_count == 0 {
            return Ok(0);
        }

        // 1. Try immediate non-blocking pop for the first frame
        let mut got_first = self.ring.pop_frame(&mut frames[0])?.is_some();

        if !got_first {
            let timeout_dur = timeout.unwrap_or(Duration::from_millis(100));
            if timeout_dur.is_zero() {
                return Err(ChannelError::Timeout);
            }

            // Adaptive short spin before falling back to cross-process kernel wait
            for _ in 0..64 {
                std::hint::spin_loop();
                if self.ring.pop_frame(&mut frames[0])?.is_some() {
                    got_first = true;
                    break;
                }
            }

            if !got_first {
                let deadline = Instant::now() + timeout_dur;
                loop {
                    let now = Instant::now();
                    if now >= deadline {
                        return Err(ChannelError::Timeout);
                    }
                    let wait_dur = (deadline - now).min(Duration::from_millis(10));
                    unsafe { ShmSignaler::wait(self.ring.not_empty_sync(), wait_dur) };

                    if self.ring.pop_frame(&mut frames[0])?.is_some() {
                        break;
                    }
                }
            }
        }

        let mut count = 1;
        // 2. Speculative non-blocking drain for remaining available slots
        while count < max_count {
            match self.ring.pop_frame(&mut frames[count])? {
                Some(_) => count += 1,
                None => break,
            }
        }

        Ok(count)
    }
}

pub struct ShmOutputChannel {
    name: String,
    ring: ShmRingBuffer,
}

impl ShmOutputChannel {
    pub fn open<P: AsRef<Path>>(name: impl Into<String>, path: P) -> Result<Self, ChannelError> {
        Self::open_with_capacity(name, path, DEFAULT_CAPACITY)
    }

    pub fn open_with_capacity<P: AsRef<Path>>(
        name: impl Into<String>,
        path: P,
        capacity: usize,
    ) -> Result<Self, ChannelError> {
        let ring = ShmRingBuffer::open_or_create(path, capacity)?;
        Ok(Self {
            name: name.into(),
            ring,
        })
    }
}

impl OutputChannel for ShmOutputChannel {
    fn name(&self) -> &str {
        &self.name
    }

    fn send(&self, data: &[u8]) -> Result<usize, ChannelError> {
        let mut was_empty = false;
        match self.ring.push_with_state(data, Some(&mut was_empty)) {
            Ok(n) => {
                if was_empty {
                    unsafe { ShmSignaler::notify_one(self.ring.not_empty_sync()) };
                }
                Ok(n)
            }
            Err(ChannelError::Timeout) => {
                // Adaptive backpressure retry loop matching C++ ShmOutputChannel
                let start = Instant::now();
                let max_wait = Duration::from_secs(2);
                let mut retry = 0u32;
                while start.elapsed() < max_wait {
                    if retry < 64 {
                        std::hint::spin_loop();
                    } else if retry < 256 {
                        std::thread::yield_now();
                    } else {
                        unsafe { ShmSignaler::wait(self.ring.not_full_sync(), Duration::from_millis(2)) };
                    }
                    retry += 1;

                    if let Ok(n) = self.ring.push_with_state(data, Some(&mut was_empty)) {
                        if was_empty {
                            unsafe { ShmSignaler::notify_one(self.ring.not_empty_sync()) };
                        }
                        return Ok(n);
                    }
                }
                Err(ChannelError::Timeout)
            }
            Err(e) => Err(e),
        }
    }

    fn send_with_status(&self, data: &[u8]) -> ChannelSendStatus {
        match self.send(data) {
            Ok(_) => ChannelSendStatus::Success,
            Err(ChannelError::Timeout) => ChannelSendStatus::QueueFull,
            Err(_) => ChannelSendStatus::FatalError,
        }
    }

    fn send_vectored(&self, bufs: &[IoSlice<'_>]) -> Result<usize, ChannelError> {
        let mut was_empty = false;
        let n = self.ring.push_vectored_with_state(bufs, Some(&mut was_empty))?;
        if was_empty {
            unsafe { ShmSignaler::notify_one(self.ring.not_empty_sync()) };
        }
        Ok(n)
    }

    fn send_batch(&self, frames: &[&[u8]]) -> Result<usize, ChannelError> {
        let mut sent = 0;
        let mut retry = 0u32;
        while sent < frames.len() {
            let mut was_empty = false;
            match self
                .ring
                .push_batch_with_state(&frames[sent..], Some(&mut was_empty))
            {
                Ok(0) => break,
                Ok(n) => {
                    if was_empty {
                        unsafe { ShmSignaler::notify_one(self.ring.not_empty_sync()) };
                    }
                    sent += n;
                    retry = 0;
                }
                Err(ChannelError::Timeout) => {
                    if retry < 64 {
                        std::hint::spin_loop();
                    } else if retry < 256 {
                        std::thread::yield_now();
                    } else {
                        unsafe {
                            ShmSignaler::wait(self.ring.not_full_sync(), Duration::from_millis(2))
                        };
                    }
                    retry += 1;
                }
                Err(e) => return Err(e),
            }
        }
        Ok(sent)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::Arc;

    #[test]
    fn test_shm_ring_roundtrip_and_signaler_wakeup() {
        let path = std::env::temp_dir().join(format!(
            "proxy_shm_test_{}_{}.dat",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));

        let mut rx = ShmInputChannel::open("in", &path).unwrap();
        let tx = Arc::new(ShmOutputChannel::open("out", &path).unwrap());

        let tx_clone = tx.clone();
        let producer = std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(15));
            tx_clone.send(b"hello shm").unwrap();
            let v1 = IoSlice::new(b"vec_");
            let v2 = IoSlice::new(b"msg");
            tx_clone.send_vectored(&[v1, v2]).unwrap();
        });

        let mut frame1 = IngressFrame::empty();
        let n1 = rx
            .receive_frame(&mut frame1, Some(Duration::from_millis(500)))
            .unwrap();
        assert_eq!(n1, 9);
        assert_eq!(frame1.payload(), b"hello shm");
        assert!(frame1.is_lease_active());
        frame1.settle(Settlement::Ack);

        let mut frames = [IngressFrame::empty()];
        let cnt = rx
            .receive_batch(&mut frames, Some(Duration::from_millis(500)))
            .unwrap();
        assert_eq!(cnt, 1);
        assert_eq!(frames[0].payload(), b"vec_msg");
        frames[0].settle(Settlement::Ack);

        producer.join().unwrap();
        let _ = std::fs::remove_file(&path);
    }
}
