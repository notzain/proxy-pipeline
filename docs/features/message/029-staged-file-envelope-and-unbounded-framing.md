# Staged-File Envelope Support & Unbounded Wire Framing

## 1. Overview & Problem Statement

### Why It's Needed
In `docs/features/message/028-stage-and-reference-file-pipeline.md`, payloads larger than `ShmRingBuffer`'s out-of-band slab (~64 KB) were transparently staged to memory-mapped files (`MappedFileFrameBacking` / `ShmStagedFileLease`), but two limitations remained:
1. **Lost Protocol, Metadata & Timestamp on Staged Files:** `ShmOutputChannel` wrote raw payload bytes to staged files when `envelopeBytes > MaxEnvelopeFrameBytes`, dropping `ProtocolId`, `metadata()`, and `timestampNs()`.
2. **Artificial 65 KB Wire-Format Ceiling:** `EnvelopeHeader::payloadLength` was `uint32_t` (18-byte header) and `EnvelopeView::from()` / `EnvelopeEncoder` enforced `MaxEnvelopeFrameBytes` (`65535`), preventing standard envelopes from representing multi-megabyte staged or TCP frames.

### The Solution
- **22-Byte `EnvelopeHeader`:** Widened `payloadLength` from `uint32_t` to `uint64_t` across C++ (`backend/interface/include/backend/message/EnvelopeHeader.hpp`), Rust (`crates/proxy-core/src/envelope.rs`), and Python (`tools/proxyctl/`, `tools/proxy_runner/pcap.py`).
- **Scatter-Gather Staged Writes (`pushEnveloped`):** `ShmRingBuffer::pushEnveloped()` and `pushSegments()` write `[22B EnvelopeHeader | metadata | payload]` directly into inline slots, slab blocks, or staged files (`mmap` / `writev`) with zero intermediate heap allocation.
- **Zero-Copy Lease Preservation:** `ShmStagedFileLease` tracks both `mappedSize` (full envelope) and `payloadPtr`/`payloadSize` (payload slice), and `IOutputChannel::sendBatch(span<const MessageView>)` preserves `MessageView::token()` so staged-ref forwarding remains zero-copy across hops.
- **Transport-Only Buffer Limits:** Removed `MaxEnvelopeFrameBytes` from `EnvelopeHeader`, `EnvelopeView`, and `EnvelopeEncoder`. Pool-backed channels bound reads to their `BufferPool` block size (`writable.size()` / `destination.size()`), and `UdpInputChannel` enforces `MaxDatagramBytes = 65535`.

---

## 2. Architecture & How It Works

```mermaid
flowchart LR
    MV["MessageView (proto, meta, ts, payload)"] -->|"ShmOutputChannel::sendWithStatus()"| Check{"Has ShmStagedFileLease\nand unmodified payload?"}
    Check -->|"Yes (zero-copy hop)"| Ref["pushStagedRef(path, mappedSize, format)"]
    Check -->|"No (new or withPayload())"| Push["ShmRingBuffer::pushEnveloped()"]
    Push -->|"segments: [22B hdr, meta, payload]"| Tier{"totalBytes?"}
    Tier -->|"<= 1976 B"| Inline["FlagInline slot"]
    Tier -->|"<= slabBlockSize"| Slab["FlagIndirect slab block"]
    Tier -->|"> slabBlockSize"| File["FlagStagedFile (pooled mmap / writev)"]
    Inline --> Pop["ShmRingBuffer::popFrame()"]
    Slab --> Pop
    File -->|"resolveStagedPayloadSlice()"| Pop
    Pop -->|"IngressFrame::resolveMessageView()"| View["EnvelopeView::from() -> MessageView"]
```

1. **Sending:** `ShmOutputChannel::sendWithStatus(const MessageView&)` checks whether the message carries an unmodified `ShmStagedFileLease`; if so, it increments `StagedFileHeader::refCount` and forwards `mappedSize` and `format` zero-copy. Otherwise, non-enveloped `MessageView`s go through `ShmRingBuffer::pushEnveloped()`, which serializes the 22-byte `EnvelopeHeader` on the stack and writes `{hdrBytes, metadata, payload}` in one pass.
2. **Receiving:** For `FlagStagedFile`, `ShmRingBuffer::popFrame()` maps the file (skipping the 64-byte `StagedFileHeader`) and calls `resolveStagedPayloadSlice()` to locate the payload slice inside the `EnvelopeView` for `ShmStagedFileLease`, while `IngressFrame::resolveMessageView()` parses the full mapped buffer with `EnvelopeView::from()`.

---

## 3. Design Decisions

- **Embed `EnvelopeHeader` in the Staged File Body (vs. Extending `StagedFileHeader`):**
  `StagedFileHeader` (`backend/shm/src/ShmStagedFileLease.hpp`) is a fixed 64-byte SHM-internal header stripped by `MappedFile::openShared()`. Variable-length `metadata` (up to 64 KB) cannot fit in `StagedFileHeader`, and keeping `EnvelopeHeader` in the mapped body keeps `IngressFrame` and `crates/proxy-core` completely decoupled from SHM internals.
- **Remove `MaxEnvelopeFrameBytes` from `EnvelopeView` (vs. Keeping `fromUnbounded`):**
  `EnvelopeView::from()` is a zero-copy view over an already-allocated buffer and already verifies `buffer.size() == sizeof(EnvelopeHeader) + metadataLength + payloadLength`. Enforcing `65535` inside `EnvelopeView::from()` forced a duplicate `fromUnbounded()` API in both C++ and Rust without adding memory safety. Moving size caps to the transport/pool boundaries (`UdpInputChannel`, `BufferPool` block size, TCP `max_frame_size`) keeps the wire parser uniform.
- **Preserve `MessageView::token()` in `IOutputChannel::sendBatch()`:**
  `IOutputChannel::sendBatch(span<const MessageView>)` previously stripped enveloped `MessageView`s down to `rawBuffer()` spans, which discarded `ShmStagedFileLease` tokens and caused unnecessary staged-file copies. Checking `!msg.isEnveloped() || msg.token()` preserves zero-copy forwarding.

---

## 4. Concrete Examples

Sending a >64 KB message with custom protocol, metadata, and timestamp over SHM, then rebinding its payload:

```cpp
const Backend::ProtocolId customProto { 42 };
const std::string metaStr = "ftp://archive/batch_001.tar.gz";
const std::string payload1(128 * 1024, 'P');

const Backend::MessageView msg1(
    Common::Memory::ByteView(payload1),
    { },
    9876543210123ULL,
    customProto,
    Common::Memory::ByteView(metaStr));

out1.sendWithStatus(msg1);

// Receiver resolves full EnvelopeView with protocol, metadata, and timestamp intact:
Backend::IngressFrame frame1;
in1.receiveFrame(frame1, std::chrono::milliseconds(50));
auto view1 = frame1.resolveMessageView(); // view1->protocol() == 42, view1->metadata() == metaStr

// Rebinding payload preserves protocol, metadata, and timestamp even across >4 MB one-off staged files:
const std::string payload2(5 * 1024 * 1024, 'M');
auto rebound = view1->withPayload(Common::Memory::ByteView(payload2));
out2.sendWithStatus(rebound);
```

---

## 5. Tasks / Checklist

- [x] Widen `EnvelopeHeader::payloadLength` to `uint64_t` (22 bytes) across C++, Rust, and Python tools
- [x] Implement scatter-gather `ShmRingBuffer::pushEnveloped()` and `pushSegments()`
- [x] Track `mappedSize`, `format`, and `payloadPtr`/`payloadSize` in `ShmStagedFileLease` for zero-copy forwarding
- [x] Preserve `MessageView::token()` in `IOutputChannel::sendBatch()`
- [x] Remove `MaxEnvelopeFrameBytes` from `EnvelopeHeader`, `EnvelopeView`, `EnvelopeEncoder`, and Rust `proxy-core`
- [x] Bound pool-backed channels by `writable.size()` / `destination.size()` and keep `MaxDatagramBytes = 65535` for UDP
- [x] Verify all C++ (`proxy_tests`), Rust (`cargo test`), and Python (`test_envelope.py`) tests pass
