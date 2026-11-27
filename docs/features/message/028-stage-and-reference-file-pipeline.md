# 028: Mapped-File Frame Backing & Oversized SHM Staging (`MappedFileFrameBacking`, `StagedFilePool`, `file_ingress_handler`, `file_egress_handler`)

## 1. Overview & Problem Statement

### Why It's Needed
Even with `backend-shm`'s 64 KB out-of-band slab (`docs/features/message/027-shm-out-of-band-slab-and-ingress-headroom.md`), multi-megabyte files (e.g., 10 MB–1 GB XML documents or binary artifacts) and oversized TCP frames exceed `MaxEnvelopeFrameBytes` (`65535` B). Furthermore, handlers like `xml_verification_handler`, `file_ingress_handler`, `tcp_ingress_handler`, or `file_egress_handler` should not have to know about staging or transport-level file references—they should simply read and write `MessageView::payload()` as usual.

---

## 2. Architecture & How It Works

`IngressFrame` supports `Backend::MappedFileFrameBacking` (`Common::Io::MappedFile` + optional `Backend::Lease`), allowing any file to back an `IngressFrame` directly without copying into a `BufferPool` block.

For cross-process SHM hops, oversized staging is kept **strictly internal to `backend/shm`**:
1. `FileIngressHandler` memory-maps incoming files from `file.watch_dir` and sends `MessageView(mapped->span())` through its `IOutputChannel`. `TcpInputChannel` moves oversized (> 65,664 B) parsed frames into `LeasedFrameBacking` with zero disk I/O.
2. When `ShmOutputChannel` receives a message larger than `ShmRingBuffer::maxMessageBytes()` (or `MaxEnvelopeFrameBytes` for raw `MessageView`s):
   - If the incoming `MessageView::token()` is already a `ShmStagedFileLease` with unchanged payload bounds, `ShmOutputChannel` atomically increments `StagedFileHeader::refCount` and forwards the existing staged file path via `ShmRingBuffer::pushStagedRef()` (zero copy, zero file write).
   - Otherwise, `ShmRingBuffer::push()` stages the payload with a 64-byte `StagedFileHeader` (`STGF`, atomic `refCount`, `payloadSize`, `flags`) into `/dev/shm/proxy_stage` (Linux) or `/tmp/proxy_stage` (other platforms) and writes a `ShmSlot::FlagStagedFile` descriptor into the ring slot:
     - **Pooled path (`≤ 4 MB`)**: `StagedFilePool` (16 pre-mapped reusable `shm_pool_*` files) acquires an idle slot via `refCount` `CAS(0 → 1)` and writes directly into the cached mapping (`FlagPooled`).
     - **One-off fallback (`> 4 MB` or pool full)**: Uses hybrid `::writev()` (< 2 MB) or `ftruncate` + `mmap` (≥ 2 MB) into `shm_stage_*`. Stale `shm_pool_*` / `shm_stage_*` files older than 5 minutes are pruned once per process on startup.
3. `ShmRingBuffer::popFrame()` (C++ and Rust `crates/proxy-shm`) immediately releases the SHM slot, maps the staged file (reusing a process-local `MAP_SHARED` cache for `FlagPooled` files), and attaches a `Lease` whose `settle()` decrements `refCount` and unlinks one-off files when `refCount` hits `0`.
4. `MessageView` and `IOutputChannel` remain completely unaware of staging or filesystem paths—network channels (`TcpOutputChannel`, `UdpOutputChannel`) are untouched.

### Key Components
* **`Backend::MappedFileFrameBacking`** (`backend/interface/include/backend/message/IngressFrame.hpp`, `IngressFrame.cpp`):
  `{ Common::Io::MappedFile file; Lease lease; }` alternative in `FrameBacking` (keeping `sizeof(IngressFrame) == 64`).
* **`Common::Io::MappedFile::openShared()` & `write()`** (`common/include/common/io/MappedFile.hpp`, `MappedFile.cpp`):
  Supports `MAP_SHARED` mappings with a `payloadOffset` and `expectedPayloadSize` for shared refcounted headers.
* **SHM-Internal `FlagStagedFile` & `StagedFilePool`** (`backend/shm/include/backend/shm/ShmRingBuffer.hpp`, `ShmRingBuffer.cpp`, `ShmStagedFileLease.hpp`, `ShmOutputChannel.cpp`, `crates/proxy-shm/src/ring_buffer.rs`):
  Tier-3 storage in `ShmRingBuffer` (`FlagInline` <= 1976 B, `FlagIndirect` <= 64 KB slab, `FlagStagedFile` > 64 KB) with refcounted multi-hop reuse and pooled file recycling.
* **`file_ingress_handler` & `file_egress_handler`** (`handler/file_ingress_handler/`, `handler/file_egress_handler/`):
  Multi-backend handlers (`SourceHandler` / `SinkHandler`) with zero staging awareness.

---

## 3. Checklist
- [x] Add `MappedFileFrameBacking` (`MappedFile` + optional `Lease`) to `IngressFrame`.
- [x] Implement SHM-internal `ShmSlot::FlagStagedFile` tier, `StagedFilePool`, consumer `mmap` cache, and refcounted multi-hop reuse in `backend/shm` and `crates/proxy-shm`.
- [x] Keep `MessageView`, `IOutputChannel`, `Settlement`, and handlers completely staging-agnostic.
- [x] Add oversized (> 64 KB) `TcpInputChannel` support and `file_ingress_handler` / `file_egress_handler`.
- [x] Add unit, failure-path (`[grow-fail]`), and end-to-end 1 MB SHM pipeline tests in `test/TestStageAndReference.cpp`.
