use memmap2::{MmapMut, MmapOptions};
use proxy_core::channel::{ChannelError, InputChannel, OutputChannel};
use std::fs::{File, OpenOptions};
use std::io::IoSlice;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::Duration;
use tracing::info;

pub const SHM_MAGIC: u32 = 0x5052_5859; // 'PRXY'
pub const SHM_VERSION: u32 = 3;
pub const DEFAULT_CAPACITY: usize = 1024;
pub const SLOT_PAYLOAD_SIZE: usize = 1976;
pub const SLOT_SIZE: usize = 2048;
pub const HEADER_SIZE: usize = 576; // sizeof(ShmHeader) in C++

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
    _reserved_sync: [u8; 384],
}

const _: () = assert!(std::mem::size_of::<RawShmHeader>() == HEADER_SIZE);

pub struct ShmRingBuffer {
    pub path: PathBuf,
    _file: File,
    mmap: MmapMut,
    capacity: usize,
}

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

        if is_new {
            file.set_len(file_size as u64)?;
        } else {
            // Wait briefly if another process just created the file and is still sizing it.
            for _ in 0..100 {
                if file.metadata()?.len() >= HEADER_SIZE as u64 {
                    break;
                }
                std::thread::sleep(Duration::from_millis(1));
            }
            if file.metadata()?.len() < HEADER_SIZE as u64 {
                return Err(ChannelError::Io(std::io::Error::new(
                    std::io::ErrorKind::InvalidData,
                    "SHM file smaller than header",
                )));
            }
        }

        let mut mmap = unsafe { MmapOptions::new().map_mut(&file)? };

        let actual_capacity = if is_new {
            // Initialize slots and metadata before publishing `magic`.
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

        info!(path = %path.display(), capacity = actual_capacity, file_size, "Mapped SHM ringbuffer");

        Ok(Self {
            path,
            _file: file,
            mmap,
            capacity: actual_capacity,
        })
    }

    #[inline]
    fn header(&self) -> &RawShmHeader {
        unsafe { &*(self.mmap.as_ptr() as *const RawShmHeader) }
    }

    #[inline]
    fn slot_ptr(&self, slot_idx: usize) -> *mut u8 {
        unsafe { self.mmap.as_ptr().add(HEADER_SIZE + (slot_idx * SLOT_SIZE)) as *mut u8 }
    }

    pub fn push(&self, data: &[u8]) -> Result<usize, ChannelError> {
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
                    let len = unsafe {
                        let len_ptr = slot_base.add(8) as *const u32;
                        *len_ptr as usize
                    };

                    if buffer.len() < len {
                        return Err(ChannelError::BufferTooSmall {
                            capacity: buffer.len(),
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
}

pub struct ShmInputChannel {
    name: String,
    ring: ShmRingBuffer,
}

impl ShmInputChannel {
    pub fn open<P: AsRef<Path>>(name: impl Into<String>, path: P) -> Result<Self, ChannelError> {
        let ring = ShmRingBuffer::open_or_create(path, DEFAULT_CAPACITY)?;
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

    fn receive(&mut self, buffer: &mut [u8], timeout: Option<Duration>) -> Result<usize, ChannelError> {
        let start = std::time::Instant::now();
        let timeout_dur = timeout.unwrap_or(Duration::from_millis(100));

        loop {
            match self.ring.pop(buffer)? {
                Some(len) => return Ok(len),
                None => {
                    if start.elapsed() >= timeout_dur {
                        return Err(ChannelError::Timeout);
                    }
                    std::thread::yield_now();
                }
            }
        }
    }

    fn receive_batch(
        &mut self,
        slots: &mut [proxy_core::slot::BufferSlot<'_>],
        timeout: Option<Duration>,
    ) -> Result<usize, ChannelError> {
        let max_count = slots.len();
        if max_count == 0 {
            return Ok(0);
        }

        for slot in slots.iter_mut() {
            slot.reset();
        }

        // 1. Initial receive respecting timeout for the first slot
        let first_len = self.receive(slots[0].buffer, timeout)?;
        slots[0].size = first_len;
        let mut count = 1;

        // 2. Speculative non-blocking drain for remaining available slots in the ring buffer
        while count < max_count {
            match self.ring.pop(slots[count].buffer)? {
                Some(len) => {
                    slots[count].size = len;
                    count += 1;
                }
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
        let ring = ShmRingBuffer::open_or_create(path, DEFAULT_CAPACITY)?;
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
        self.ring.push(data)
    }

    fn send_vectored(&self, bufs: &[IoSlice<'_>]) -> Result<usize, ChannelError> {
        self.ring.push_vectored(bufs)
    }

    fn send_batch(&self, frames: &[&[u8]]) -> Result<usize, ChannelError> {
        let mut sent = 0;
        while sent < frames.len() {
            match self.ring.push_batch(&frames[sent..]) {
                Ok(0) => break,
                Ok(n) => sent += n,
                Err(ChannelError::Timeout) => std::thread::yield_now(),
                Err(e) => return Err(e),
            }
        }
        Ok(sent)
    }
}
