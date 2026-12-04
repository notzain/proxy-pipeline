use crate::sync::{CacheAligned, ShmSignaler, ShmSyncBlock};
use memmap2::{MmapMut, MmapOptions};
use proxy_core::channel::{ChannelError, ChannelSendStatus, InputChannel, OutputChannel};
use proxy_core::envelope::PayloadFormat;
use proxy_core::frame::IngressFrame;
use proxy_core::lease::{Lease, Settlement, Settler};
use std::fs::{File, OpenOptions, Permissions};
use std::io::IoSlice;
use std::os::unix::fs::PermissionsExt;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU32, AtomicU64, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};
use tracing::info;

pub const SHM_MAGIC: u32 = 0x5052_5859; // 'PRXY'
pub const SHM_VERSION: u32 = 6;
pub const DEFAULT_CAPACITY: usize = 1024;
pub const SLOT_PAYLOAD_SIZE: usize = 1976;
pub const SLOT_SIZE: usize = 2048;
pub const DEFAULT_SLAB_CAPACITY: usize = 64;
pub const MAX_AUTO_SLAB_CAPACITY: usize = 1024;
pub const DEFAULT_SLAB_BLOCK_SIZE: usize = 65664;
pub const INVALID_SLAB_INDEX: u32 = u32::MAX;
pub const SLOT_FLAG_INLINE: u32 = 0;
pub const SLOT_FLAG_INDIRECT: u32 = 1;
pub const SLOT_FLAG_STAGED_FILE: u32 = 2;
pub const SLOT_FLAG_ABANDONED: u32 = 3;
pub const SLOT_FLAG_STORAGE_MASK: u32 = 0xFF;
pub const SLOT_FLAG_FORMAT_RAW: u32 = 1 << 8;
pub const HEADER_SIZE: usize = std::mem::size_of::<RawShmHeader>();

pub const fn compute_slab_capacity(ring_capacity: usize) -> usize {
    let scaled = ring_capacity / 16;
    if scaled < DEFAULT_SLAB_CAPACITY {
        DEFAULT_SLAB_CAPACITY
    } else if scaled > MAX_AUTO_SLAB_CAPACITY {
        MAX_AUTO_SLAB_CAPACITY
    } else {
        scaled
    }
}

#[repr(C)]
pub struct ShmMeta {
    pub magic: u32,
    pub version: u32,
    pub capacity: u32,
    pub slot_payload_size: u32,
    pub slab_capacity: u32,
    pub slab_block_size: u32,
}

/// Control block matching C++ `ShmHeader` (v6).
#[repr(C, align(64))]
pub struct RawShmHeader {
    pub meta: CacheAligned<ShmMeta>,
    pub write_index: CacheAligned<AtomicU64>,
    pub read_index: CacheAligned<AtomicU64>,
    pub slab_head: CacheAligned<AtomicU64>,
    pub not_empty_sync: ShmSyncBlock,
    pub not_full_sync: ShmSyncBlock,
}

const _: () = assert!(std::mem::offset_of!(RawShmHeader, write_index) == 64);
const _: () = assert!(std::mem::offset_of!(RawShmHeader, read_index) == 128);
const _: () = assert!(std::mem::offset_of!(RawShmHeader, slab_head) == 192);
const _: () = assert!(std::mem::offset_of!(RawShmHeader, not_empty_sync) == 256);
const _: () = assert!(std::mem::offset_of!(RawShmHeader, not_full_sync) == 384);
const _: () = assert!(std::mem::size_of::<RawShmHeader>() == 512);

#[repr(C, align(64))]
struct ShmSlot {
    seq: AtomicU64,
    len: u32,
    flags: u32,
    payload: [u8; SLOT_PAYLOAD_SIZE],
}

const _: () = assert!(std::mem::size_of::<ShmSlot>() == SLOT_SIZE);

struct ShmMmap {
    _file: File,
    mmap: MmapMut,
    slab_next_offset: usize,
    slab_storage_offset: usize,
    slab_capacity: usize,
    slab_block_size: usize,
}

// Safety: `MmapMut` points to a shared memory mapping whose slots are synchronized atomically.
unsafe impl Send for ShmMmap {}
unsafe impl Sync for ShmMmap {}

impl ShmMmap {
    #[inline]
    fn header(&self) -> &RawShmHeader {
        unsafe { &*(self.mmap.as_ptr() as *const RawShmHeader) }
    }

    #[inline]
    fn slot(&self, slot_idx: usize) -> &ShmSlot {
        unsafe {
            let ptr = self.mmap.as_ptr().add(HEADER_SIZE + (slot_idx * SLOT_SIZE));
            &*(ptr as *const ShmSlot)
        }
    }

    #[inline]
    #[allow(clippy::mut_from_ref)]
    unsafe fn slot_mut(&self, slot_idx: usize) -> &mut ShmSlot {
        let ptr = self.mmap.as_ptr().add(HEADER_SIZE + (slot_idx * SLOT_SIZE)) as *mut ShmSlot;
        &mut *ptr
    }

    #[inline]
    fn not_empty_sync(&self) -> *mut ShmSyncBlock {
        &raw const self.header().not_empty_sync as *mut ShmSyncBlock
    }

    #[inline]
    fn not_full_sync(&self) -> *mut ShmSyncBlock {
        &raw const self.header().not_full_sync as *mut ShmSyncBlock
    }

    #[inline]
    fn slab_next(&self, idx: usize) -> &AtomicU32 {
        unsafe {
            let ptr = self.mmap.as_ptr().add(self.slab_next_offset + idx * 4) as *const AtomicU32;
            &*ptr
        }
    }

    #[inline]
    fn slab_block_ptr(&self, idx: u32) -> *const u8 {
        unsafe {
            self.mmap
                .as_ptr()
                .add(self.slab_storage_offset + (idx as usize) * self.slab_block_size)
        }
    }

    #[inline]
    fn release_slab_block(&self, idx: u32) {
        if (idx as usize) >= self.slab_capacity {
            return;
        }
        let head_atom = &self.header().slab_head;
        let mut head = head_atom.load(Ordering::Acquire);
        loop {
            let head_idx = (head & 0xFFFF_FFFF) as u32;
            let tag = ((head >> 32) as u32).wrapping_add(1);
            self.slab_next(idx as usize).store(head_idx, Ordering::Relaxed);
            let new_head = ((tag as u64) << 32) | (idx as u64);
            if head_atom
                .compare_exchange_weak(head, new_head, Ordering::Release, Ordering::Acquire)
                .is_ok()
            {
                return;
            }
            head = head_atom.load(Ordering::Acquire);
        }
    }
}

struct ShmSlotLease {
    shared: Arc<ShmMmap>,
    slot_idx: usize,
    slab_index: u32,
    release_sequence: u64,
    notify_not_full: bool,
}

impl Settler for ShmSlotLease {
    fn settle(&self, _outcome: Settlement) {
        if self.slab_index != INVALID_SLAB_INDEX {
            self.shared.release_slab_block(self.slab_index);
        }
        self.shared
            .slot(self.slot_idx)
            .seq
            .store(self.release_sequence, Ordering::Release);
        if self.notify_not_full {
            unsafe {
                ShmSignaler::notify_one_if_waiting(self.shared.not_full_sync());
            }
        }
    }
}

pub struct ShmRingBuffer {
    pub path: PathBuf,
    shared: Arc<ShmMmap>,
    capacity: usize,
}

impl ShmRingBuffer {
    pub fn open_or_create<P: AsRef<Path>>(path: P, capacity: usize) -> Result<Self, ChannelError> {
        if capacity == 0 || !capacity.is_power_of_two() {
            return Err(ChannelError::Io(std::io::Error::new(
                std::io::ErrorKind::InvalidInput,
                "SHM ring capacity must be a non-zero power of two",
            )));
        }

        let path = path.as_ref().to_path_buf();
        let default_slab_cap = compute_slab_capacity(capacity);
        let slots_end = HEADER_SIZE + (capacity * SLOT_SIZE);
        let slab_next_bytes = default_slab_cap * 4;
        let slab_storage_offset = (slots_end + slab_next_bytes + 63) & !63usize;
        let file_size = slab_storage_offset + (default_slab_cap * DEFAULT_SLAB_BLOCK_SIZE);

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

        file.lock()?;
        file.set_permissions(Permissions::from_mode(0o600))?;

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

        let (actual_capacity, slab_cap, slab_blk_sz) = if is_new {
            // Initialize slots, sync blocks, and metadata before releasing file lock.
            for i in 0..capacity {
                unsafe {
                    let slot = &mut *(mmap.as_ptr().add(HEADER_SIZE + (i * SLOT_SIZE)) as *mut ShmSlot);
                    slot.seq.store(i as u64, Ordering::Release);
                    slot.len = 0;
                    slot.flags = SLOT_FLAG_INLINE;
                }
            }
            for i in 0..default_slab_cap {
                let next_val = if i + 1 < default_slab_cap {
                    (i + 1) as u32
                } else {
                    INVALID_SLAB_INDEX
                };
                unsafe {
                    let next_ptr = mmap.as_ptr().add(slots_end + i * 4) as *mut AtomicU32;
                    (*next_ptr).store(next_val, Ordering::Relaxed);
                }
            }
            let header = unsafe { &mut *(mmap.as_mut_ptr() as *mut RawShmHeader) };
            header.meta.version = SHM_VERSION;
            header.meta.capacity = capacity as u32;
            header.meta.slot_payload_size = SLOT_PAYLOAD_SIZE as u32;
            header.meta.slab_capacity = default_slab_cap as u32;
            header.meta.slab_block_size = DEFAULT_SLAB_BLOCK_SIZE as u32;
            header.write_index.store(0, Ordering::Release);
            header.read_index.store(0, Ordering::Release);
            header.slab_head.store(0, Ordering::Release);
            unsafe {
                ShmSignaler::init(&mut header.not_empty_sync);
                ShmSignaler::init(&mut header.not_full_sync);
            }
            std::sync::atomic::fence(Ordering::Release);
            header.meta.magic = SHM_MAGIC;
            (capacity, default_slab_cap, DEFAULT_SLAB_BLOCK_SIZE)
        } else {
            let header = unsafe { &*(mmap.as_ptr() as *const RawShmHeader) };
            if header.meta.magic != SHM_MAGIC {
                return Err(ChannelError::Io(std::io::Error::new(
                    std::io::ErrorKind::InvalidData,
                    format!("Invalid SHM magic: 0x{:08x}", header.meta.magic),
                )));
            }
            if header.meta.version != SHM_VERSION {
                return Err(ChannelError::Io(std::io::Error::new(
                    std::io::ErrorKind::InvalidData,
                    format!("Unsupported SHM version: {}", header.meta.version),
                )));
            }
            let cap = header.meta.capacity as usize;
            let slab_cap = header.meta.slab_capacity as usize;
            let slab_blk_sz = header.meta.slab_block_size as usize;
            if cap == 0
                || !cap.is_power_of_two()
                || header.meta.slot_payload_size != SLOT_PAYLOAD_SIZE as u32
                || slab_cap == 0
                || slab_blk_sz == 0
            {
                return Err(ChannelError::Io(std::io::Error::new(
                    std::io::ErrorKind::InvalidData,
                    "Invalid SHM ring geometry",
                )));
            }
            (cap, slab_cap, slab_blk_sz)
        };

        let actual_slots_end = HEADER_SIZE + (actual_capacity * SLOT_SIZE);
        let actual_slab_storage_offset = (actual_slots_end + slab_cap * 4 + 63) & !63usize;

        let _ = file.unlock();

        info!(path = %path.display(), capacity = actual_capacity, file_size, "Mapped SHM ringbuffer");

        Ok(Self {
            path,
            shared: Arc::new(ShmMmap {
                _file: file,
                mmap,
                slab_next_offset: actual_slots_end,
                slab_storage_offset: actual_slab_storage_offset,
                slab_capacity: slab_cap,
                slab_block_size: slab_blk_sz,
            }),
            capacity: actual_capacity,
        })
    }

    #[inline]
    fn header(&self) -> &RawShmHeader {
        self.shared.header()
    }

    #[inline]
    pub fn not_empty_sync(&self) -> *mut ShmSyncBlock {
        self.shared.not_empty_sync()
    }

    #[inline]
    pub fn not_full_sync(&self) -> *mut ShmSyncBlock {
        self.shared.not_full_sync()
    }

    #[inline]
    fn slot(&self, slot_idx: usize) -> &ShmSlot {
        self.shared.slot(slot_idx)
    }

    pub fn push(&self, data: &[u8]) -> Result<usize, ChannelError> {
        self.push_with_state(data, None)
    }

    pub fn push_with_state(
        &self,
        data: &[u8],
        was_empty: Option<&mut bool>,
    ) -> Result<usize, ChannelError> {
        self.push_vectored_with_state(&[IoSlice::new(data)], was_empty)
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
            let slot = self.slot(slot_idx);
            let seq = slot.seq.load(Ordering::Acquire);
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
                        let slot_mut = self.shared.slot_mut(slot_idx);
                        slot_mut.len = total_len as u32;
                        slot_mut.flags = SLOT_FLAG_INLINE;
                        let mut offset = 0usize;
                        for b in bufs {
                            let n = b.len();
                            if n > 0 {
                                slot_mut.payload[offset..offset + n].copy_from_slice(b);
                                offset += n;
                            }
                        }
                        slot_mut.seq.store(pos + 1, Ordering::Release);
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
                let seq = self.slot(slot_idx).seq.load(Ordering::Acquire);
                let diff = (seq as i64) - (p as i64);
                if diff == 0 {
                    avail += 1;
                } else {
                    break;
                }
            }

            if avail == 0 {
                let slot_idx = (pos & mask) as usize;
                let seq = self.slot(slot_idx).seq.load(Ordering::Acquire);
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
                    unsafe {
                        let slot_mut = self.shared.slot_mut(slot_idx);
                        slot_mut.len = frame.len() as u32;
                        slot_mut.flags = SLOT_FLAG_INLINE;
                        slot_mut.payload[..frame.len()].copy_from_slice(frame);
                        slot_mut.seq.store(p + 1, Ordering::Release);
                    }
                }
                return Ok(avail);
            }
            pos = header.write_index.load(Ordering::Relaxed);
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
            let slot = self.slot(slot_idx);
            let seq = slot.seq.load(Ordering::Acquire);
            let diff = (seq as i64) - ((pos + 1) as i64);

            if diff == 0 {
                if header
                    .read_index
                    .compare_exchange_weak(pos, pos + 1, Ordering::AcqRel, Ordering::Relaxed)
                    .is_ok()
                {
                    let w = header.write_index.load(Ordering::Relaxed);
                    let was_full = w.saturating_sub(pos) >= self.capacity as u64;
                    let len = slot.len as usize;
                    let flags = slot.flags;
                    let storage_flag = flags & SLOT_FLAG_STORAGE_MASK;

                    if storage_flag == SLOT_FLAG_ABANDONED {
                        slot.seq
                            .store(pos + (self.capacity as u64), Ordering::Release);
                        if was_full {
                            unsafe { ShmSignaler::notify_one_if_waiting(self.not_full_sync()) };
                        }
                        pos = header.read_index.load(Ordering::Relaxed);
                        continue;
                    }

                    let format = if (flags & SLOT_FLAG_FORMAT_RAW) != 0 {
                        PayloadFormat::Raw
                    } else {
                        PayloadFormat::Enveloped
                    };

                    let (payload_ptr, slab_index) = if storage_flag == SLOT_FLAG_INLINE {
                        if len > SLOT_PAYLOAD_SIZE {
                            slot.seq
                                .store(pos + (self.capacity as u64), Ordering::Release);
                            if was_full {
                                unsafe { ShmSignaler::notify_one_if_waiting(self.not_full_sync()) };
                            }
                            return Err(ChannelError::BufferTooSmall {
                                capacity: SLOT_PAYLOAD_SIZE,
                                needed: len,
                            });
                        }
                        (slot.payload.as_ptr(), INVALID_SLAB_INDEX)
                    } else if storage_flag == SLOT_FLAG_INDIRECT {
                        let idx = u32::from_le_bytes([
                            slot.payload[0],
                            slot.payload[1],
                            slot.payload[2],
                            slot.payload[3],
                        ]);
                        if len > self.shared.slab_block_size || (idx as usize) >= self.shared.slab_capacity {
                            slot.seq
                                .store(pos + (self.capacity as u64), Ordering::Release);
                            if was_full {
                                unsafe { ShmSignaler::notify_one_if_waiting(self.not_full_sync()) };
                            }
                            return Err(ChannelError::BufferTooSmall {
                                capacity: self.shared.slab_block_size,
                                needed: len,
                            });
                        }
                        (self.shared.slab_block_ptr(idx), idx)
                    } else if storage_flag == SLOT_FLAG_STAGED_FILE {
                        const HDR_SIZE: usize = 16;
                        if len < HDR_SIZE {
                            slot.seq
                                .store(pos + (self.capacity as u64), Ordering::Release);
                            if was_full {
                                unsafe { ShmSignaler::notify_one_if_waiting(self.not_full_sync()) };
                            }
                            return Err(ChannelError::BufferTooSmall {
                                capacity: SLOT_PAYLOAD_SIZE,
                                needed: len,
                            });
                        }
                        let file_size = u64::from_le_bytes(slot.payload[0..8].try_into().unwrap()) as usize;
                        let path_len = u16::from_le_bytes([slot.payload[8], slot.payload[9]]) as usize;
                        let format = if slot.payload[10] == 1 {
                            PayloadFormat::Raw
                        } else {
                            PayloadFormat::Enveloped
                        };
                        if path_len == 0 || HDR_SIZE + path_len + 1 > SLOT_PAYLOAD_SIZE {
                            slot.seq
                                .store(pos + (self.capacity as u64), Ordering::Release);
                            if was_full {
                                unsafe { ShmSignaler::notify_one_if_waiting(self.not_full_sync()) };
                            }
                            return Err(ChannelError::BufferTooSmall {
                                capacity: SLOT_PAYLOAD_SIZE,
                                needed: HDR_SIZE + path_len + 1,
                            });
                        }
                        let path_str = match std::str::from_utf8(&slot.payload[HDR_SIZE..HDR_SIZE + path_len]) {
                            Ok(s) => s.to_owned(),
                            Err(_) => {
                                slot.seq
                                    .store(pos + (self.capacity as u64), Ordering::Release);
                                if was_full {
                                    unsafe { ShmSignaler::notify_one_if_waiting(self.not_full_sync()) };
                                }
                                return Err(ChannelError::Io(std::io::Error::new(
                                    std::io::ErrorKind::InvalidData,
                                    "invalid UTF-8 in staged path",
                                )));
                            }
                        };
                        slot.seq
                            .store(pos + (self.capacity as u64), Ordering::Release);
                        if was_full {
                            unsafe { ShmSignaler::notify_one_if_waiting(self.not_full_sync()) };
                        }

                        const FILE_HDR_SIZE: usize = 64;
                        const STAGED_FILE_MAGIC: u32 = 0x5354_4746;

                        let file_path = PathBuf::from(&path_str);
                        static POOLED_MMAP_CACHE: std::sync::OnceLock<
                            std::sync::Mutex<std::collections::HashMap<PathBuf, Arc<MmapMut>>>,
                        > = std::sync::OnceLock::new();

                        let mmap: Arc<MmapMut> = {
                            let cache = POOLED_MMAP_CACHE
                                .get_or_init(|| std::sync::Mutex::new(std::collections::HashMap::new()));
                            let cached = {
                                let guard = cache.lock().unwrap();
                                guard
                                    .get(&file_path)
                                    .filter(|m| m.len() >= FILE_HDR_SIZE + file_size)
                                    .cloned()
                            };
                            if let Some(m) = cached {
                                m
                            } else {
                                let file = match OpenOptions::new().read(true).write(true).open(&file_path) {
                                    Ok(f) => f,
                                    Err(e) => {
                                        let _ = std::fs::remove_file(&file_path);
                                        return Err(ChannelError::Io(e));
                                    }
                                };
                                let m = match unsafe { MmapOptions::new().map_mut(&file) } {
                                    Ok(m) => m,
                                    Err(e) => {
                                        let _ = std::fs::remove_file(&file_path);
                                        return Err(ChannelError::Io(e));
                                    }
                                };
                                if m.len() < FILE_HDR_SIZE + file_size {
                                    drop(m);
                                    let _ = std::fs::remove_file(&file_path);
                                    return Err(ChannelError::Io(std::io::Error::new(
                                        std::io::ErrorKind::InvalidData,
                                        "staged file size mismatch",
                                    )));
                                }
                                let magic = u32::from_le_bytes(m[0..4].try_into().unwrap());
                                let hdr_payload_size =
                                    u64::from_le_bytes(m[8..16].try_into().unwrap()) as usize;
                                if magic != STAGED_FILE_MAGIC || hdr_payload_size != file_size {
                                    drop(m);
                                    let _ = std::fs::remove_file(&file_path);
                                    return Err(ChannelError::Io(std::io::Error::new(
                                        std::io::ErrorKind::InvalidData,
                                        "staged file header mismatch",
                                    )));
                                }
                                let is_pooled = (u32::from_le_bytes(m[16..20].try_into().unwrap()) & 1) != 0;
                                let arc_m = Arc::new(m);
                                if is_pooled {
                                    const MAX_CACHED_MMAPS: usize = 64;
                                    let mut guard = cache.lock().unwrap();
                                    if !guard.contains_key(&file_path) && guard.len() >= MAX_CACHED_MMAPS {
                                        if let Some(evict_key) = guard.keys().next().cloned() {
                                            guard.remove(&evict_key);
                                        }
                                    }
                                    guard.insert(file_path.clone(), Arc::clone(&arc_m));
                                }
                                arc_m
                            }
                        };

                        struct StagedFileLease {
                            mmap: Arc<MmapMut>,
                            path: PathBuf,
                        }
                        impl Settler for StagedFileLease {
                            fn settle(&self, _outcome: Settlement) {
                                let is_pooled = (u32::from_le_bytes(
                                    self.mmap[16..20].try_into().unwrap(),
                                ) & 1)
                                    != 0;
                                let ref_count =
                                    unsafe { &*(self.mmap.as_ptr().add(4) as *const AtomicU32) };
                                if ref_count.fetch_sub(1, Ordering::AcqRel) == 1 && !is_pooled {
                                    let _ = std::fs::remove_file(&self.path);
                                }
                            }
                        }

                        let timestamp_ns = u64::from_le_bytes(mmap[24..32].try_into().unwrap());
                        let ptr = unsafe { mmap.as_ptr().add(FILE_HDR_SIZE) };
                        let lease = Lease::from_settler(StagedFileLease {
                            mmap,
                            path: file_path,
                        });
                        unsafe {
                            frame.assign_raw_parts(ptr, file_size, lease, format);
                        }
                        frame.set_timestamp_ns(timestamp_ns);
                        return Ok(Some(file_size));
                    } else {
                        slot.seq
                            .store(pos + (self.capacity as u64), Ordering::Release);
                        if was_full {
                            unsafe { ShmSignaler::notify_one_if_waiting(self.not_full_sync()) };
                        }
                        return Err(ChannelError::BufferTooSmall {
                            capacity: SLOT_PAYLOAD_SIZE,
                            needed: len,
                        });
                    };

                    let lease = Lease::from_settler(ShmSlotLease {
                        shared: self.shared.clone(),
                        slot_idx,
                        slab_index,
                        release_sequence: pos + (self.capacity as u64),
                        notify_not_full: was_full,
                    });
                    unsafe {
                        frame.assign_raw_parts(payload_ptr, len, lease, format);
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
                    let mut pop_res = Ok(None);
                    let signaled = unsafe {
                        ShmSignaler::wait_until(
                            self.ring.not_empty_sync(),
                            || {
                                pop_res = self.ring.pop_frame(&mut frames[0]);
                                matches!(pop_res, Ok(Some(_)) | Err(_))
                            },
                            wait_dur,
                        )
                    };
                    match pop_res {
                        Ok(Some(_)) => break,
                        Ok(None) if signaled => break,
                        Ok(None) => {}
                        Err(e) => return Err(e),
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

    fn send_with_retry<F>(&self, mut op: F) -> Result<usize, ChannelError>
    where
        F: FnMut(&mut bool) -> Result<usize, ChannelError>,
    {
        let start = Instant::now();
        let max_wait = Duration::from_secs(2);
        let mut retry = 0u32;
        loop {
            let mut was_empty = false;
            match op(&mut was_empty) {
                Ok(n) => {
                    unsafe { ShmSignaler::notify_one_if_waiting(self.ring.not_empty_sync()) };
                    return Ok(n);
                }
                Err(ChannelError::Timeout) if start.elapsed() < max_wait => {
                    if retry < 64 {
                        std::hint::spin_loop();
                    } else if retry < 256 {
                        std::thread::yield_now();
                    } else {
                        let mut op_res = Err(ChannelError::Timeout);
                        let ok = unsafe {
                            ShmSignaler::wait_until(
                                self.ring.not_full_sync(),
                                || {
                                    let mut empty = false;
                                    op_res = op(&mut empty);
                                    !matches!(op_res, Err(ChannelError::Timeout))
                                },
                                Duration::from_millis(2),
                            )
                        };
                        if ok {
                            match op_res {
                                Ok(n) => {
                                    unsafe {
                                        ShmSignaler::notify_one_if_waiting(
                                            self.ring.not_empty_sync(),
                                        )
                                    };
                                    return Ok(n);
                                }
                                Err(e) => return Err(e),
                            }
                        }
                    }
                    retry += 1;
                }
                Err(e) => return Err(e),
            }
        }
    }
}

impl OutputChannel for ShmOutputChannel {
    fn name(&self) -> &str {
        &self.name
    }

    fn send(&self, data: &[u8]) -> Result<usize, ChannelError> {
        self.send_with_retry(|was_empty| self.ring.push_with_state(data, Some(was_empty)))
    }

    fn send_with_status(&self, data: &[u8]) -> ChannelSendStatus {
        match self.send(data) {
            Ok(_) => ChannelSendStatus::Success,
            Err(ChannelError::Timeout) => ChannelSendStatus::QueueFull,
            Err(_) => ChannelSendStatus::FatalError,
        }
    }

    fn send_vectored(&self, bufs: &[IoSlice<'_>]) -> Result<usize, ChannelError> {
        self.send_with_retry(|was_empty| self.ring.push_vectored_with_state(bufs, Some(was_empty)))
    }

    fn send_batch(&self, frames: &[&[u8]]) -> Result<usize, ChannelError> {
        let mut sent = 0;
        while sent < frames.len() {
            match self.send_with_retry(|was_empty| {
                self.ring
                    .push_batch_with_state(&frames[sent..], Some(was_empty))
            }) {
                Ok(0) => break,
                Ok(n) => sent += n,
                Err(ChannelError::Timeout) if sent > 0 => return Ok(sent),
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
