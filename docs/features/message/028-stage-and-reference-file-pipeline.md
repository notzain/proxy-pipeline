# 028: Mapped-File Frame Backing & Oversized SHM Staging (`MappedFileFrameBacking`, `file_ingress_handler`, `file_egress_handler`)

## 1. Overview & Problem Statement

### Why It's Needed
Even with `backend-shm`'s 64 KB out-of-band slab (`docs/features/message/027-shm-out-of-band-slab-and-ingress-headroom.md`), multi-megabyte files (e.g., 10 MB–1 GB XML documents or binary artifacts) exceed `MaxEnvelopeFrameBytes` (`65535` B). Furthermore, handlers like `xml_verification_handler`, `file_ingress_handler`, or `file_egress_handler` should not have to know about staging or transport-level file references—they should simply read and write `MessageView::payload()` as usual.

---

## 2. Architecture & How It Works

`IngressFrame` now supports `Backend::MappedFileFrameBacking` (`Common::Io::MappedFile` + optional `Backend::Lease`), allowing any file to back an `IngressFrame` directly without copying into a `BufferPool` block.

For cross-process SHM hops, oversized staging is kept **strictly internal to `backend/shm`**:
1. `FileIngressHandler` memory-maps incoming files from `file.watch_dir` and sends `MessageView(mapped->span())` through its `IOutputChannel`.
2. When `ShmOutputChannel` receives a message larger than `ShmRingBuffer::maxMessageBytes()` (or `MaxEnvelopeFrameBytes` for raw `MessageView`s), `ShmRingBuffer::push()` stages the payload into `/dev/shm/proxy_stage` (Linux) or `/tmp/proxy_stage` (other platforms) and writes a `ShmSlot::FlagStagedFile` descriptor into the ring slot.
3. `ShmRingBuffer::popFrame()` opens `Common::Io::MappedFile`, immediately releases the SHM slot so the ring is never pinned, and assigns `MappedFileFrameBacking` onto the `IngressFrame` with a cleanup `Lease` that unlinks the temporary staged file on settlement (`Ack`, `Reject`, or `Release`).
4. `MessageView` and `IOutputChannel` remain completely unaware of staging or filesystem paths—network channels (`TcpOutputChannel`, `UdpOutputChannel`) are untouched.

### Key Components
* **`Backend::MappedFileFrameBacking`** (`backend/interface/include/backend/message/IngressFrame.hpp`, `IngressFrame.cpp`):
  `{ Common::Io::MappedFile file; Lease lease; }` alternative in `FrameBacking` (keeping `sizeof(IngressFrame) == 64`). `IngressFrame::payload()` returns `file.span()`, and `IngressFrame::settle()` delegates to `lease.settle(outcome)` before unmapping.
* **SHM-Internal `FlagStagedFile`** (`backend/shm/include/backend/shm/ShmRingBuffer.hpp`, `ShmRingBuffer.cpp`, `ShmOutputChannel.cpp`):
  Tier-3 storage in `ShmRingBuffer` (`FlagInline` <= 1976 B, `FlagIndirect` <= 64 KB slab, `FlagStagedFile` > 64 KB). Preserves `PayloadFormat` (`Enveloped` or `Raw`) and unlinks staged files automatically via `Backend::Lease` upon hop settlement.
* **`file_ingress_handler` & `file_egress_handler`** (`handler/file_ingress_handler/`, `handler/file_egress_handler/`):
  Multi-backend handlers (`SourceHandler` / `SinkHandler`) with zero staging awareness.

---

## 3. Checklist
- [x] Add `MappedFileFrameBacking` (`MappedFile` + optional `Lease`) to `IngressFrame`.
- [x] Implement SHM-internal `ShmSlot::FlagStagedFile` tier in `ShmRingBuffer` and `ShmOutputChannel`.
- [x] Keep `MessageView`, `IOutputChannel`, `Settlement`, and handlers completely staging-agnostic.
- [x] Implement `file_ingress_handler` and `file_egress_handler`.
- [x] Add unit & end-to-end 1 MB SHM pipeline tests in `test/TestStageAndReference.cpp`.
