# 013 — UDS `SOCK_STREAM` Framing, `UdsStreamHeader`, and Compile-Time Mode Switch

## 1. Overview & Problem Statement

Previously, `backend-uds` (`backend/uds/`) and `crates/proxy-uds/` only supported connectionless Unix Domain Datagram sockets (`AF_UNIX`, `SOCK_DGRAM`). While datagram sockets are simple for tiny messages, they hit two practical limits:

1. **OS Datagram Size Caps**: On macOS, `net.local.dgram.maxdgram` defaults to **2,048 bytes** (only 2,026 bytes of payload after the 22-byte `EnvelopeHeader`), causing `send()` to fail with `EMSGSIZE` for any larger message. Even on Linux, `SOCK_DGRAM` is bounded by kernel `SO_SNDBUF` / `wmem_max` and drops or rejects bursts with `ENOBUFS`.
2. **Approachable Alternative to SHM for Large Payloads**: `backend-shm` supports arbitrarily large payloads via its 3-tier inline/slab/staged-file architecture, but developers debugging or onboarding often prefer a simpler socket transport that works for any message size without `mmap` rings or staged files.

To solve this while keeping datagram mode available for builds that want it, `backend-uds` now splits into dedicated **Stream** (`SOCK_STREAM`) and **Datagram** (`SOCK_DGRAM`) channel classes selected at compile time via CMake (`PROXY_UDS_MODE`) and Conan (`mode`), with matching Rust `proxy-uds` stream parity.

---

## 2. Architecture & How It Works

### Separate Channel Classes & Compile-Time Selection

`UdsBackend` (`backend/uds/src/UdsBackend.cpp`) instantiates either the stream or datagram implementation based on `PROXY_UDS_USE_STREAM` (`1` for `stream` [default], `0` for `dgram`). All four classes are compiled into `backend-uds` so `proxy_tests` always exercises both modes.

```mermaid
flowchart TD
    CFG["CMake PROXY_UDS_MODE / Conan option mode<br/>('stream' | 'dgram')"] --> UB["UdsBackend"]
    UB -->|"PROXY_UDS_USE_STREAM=1 (default)"| STR["UdsStreamInputChannel / UdsStreamOutputChannel<br/>(AF_UNIX, SOCK_STREAM + 8B UdsStreamHeader)"]
    UB -->|"PROXY_UDS_USE_STREAM=0"| DGR["UdsDgramInputChannel / UdsDgramOutputChannel<br/>(AF_UNIX, SOCK_DGRAM)"]
    STR -->|"<= BufferPool::blockSize()"| POOL["PooledFrameBacking (BufferPool)"]
    STR -->|"> BufferPool::blockSize()"| HEAP["LeasedFrameBacking (uds:stream(heap))"]
```

### Wire Framing (`UdsStreamHeader`)

Because `SOCK_STREAM` is a byte stream with no built-in message boundaries, every message is prefixed with an **8-byte big-endian `UdsStreamHeader`** (`backend/uds/include/backend/uds/UdsStreamHeader.hpp`):

| Offset | Size | Field | Purpose |
| :--- | :--- | :--- | :--- |
| `0..3` | 4 B | `Magic` (`0x55445331` / `"UDS1"`) | Detects stream desync or mismatched peers immediately |
| `4..7` | 4 B | `payloadLength` (`uint32_t`, BE) | Exact byte length of the following frame (up to 4 GiB) |

- **Sender (`UdsStreamOutputChannel`)**: Encodes `UdsStreamHeader` and transmits `[header, payload]` in a single `writev()`/`sendmsg(MSG_NOSIGNAL)` loop (coalescing up to 32 frames per `writev()` in `sendBatch()`). Uses `SO_NOSIGPIPE` on macOS and `MSG_NOSIGNAL` on Linux, and automatically reconnects once on `EPIPE`/`ECONNRESET` if the receiver restarts.
- **Receiver (`UdsStreamInputChannel`)**: Runs a non-blocking `listen()`/`accept()` server with incremental reassembly (`readInto()` → `allocatePayloadBuffer()` → `finalizeFrame()`).
  - Frames fitting in `BufferPool::blockSize()` (`65,664` bytes by default) are read directly into a pooled block (`PooledFrameBacking`, zero heap allocation).
  - Oversized frames read directly into a heap `std::vector<std::byte>` owned by a `Backend::Lease` (`uds:stream(heap)`).
  - If the peer disconnects (`EOF`) or sends an invalid magic header, the receiver closes the client socket and transparently accepts the next reconnecting sender.
- **Rust Parity (`crates/proxy-uds`)**: Uses `UnixListener`/`UnixStream` with the exact same 8-byte `"UDS1"` + length header and `FrameBacking::Owned(Vec<u8>)` (`crates/proxy-core/src/frame.rs`) for oversized frames.

---

## 3. Design Decisions

- **Why `UdsStreamHeader` instead of framing with `EnvelopeHeader`**: `IOutputChannel::send(span<const std::byte>)` accepts arbitrary raw byte spans (including non-enveloped payloads in unit tests). A dedicated 8-byte transport header keeps framing independent of envelope contents and validates `"UDS1"` magic before allocating payload buffers.
- **Why `BufferPool` + heap fallback instead of SHM-style slabs/staged files**: Messages `<= 64 KiB` already avoid heap allocation via `BufferPool`. For `> 64 KiB`, UDS already copies payload bytes through the kernel socket buffer, so adding slab allocators or refcounted staged files would add significant complexity without avoiding the kernel copy. When zero-copy multi-MiB IPC or in-flight crash replay is required, use `backend-shm` or `backend-file`.
- **Connection recovery vs. in-flight durability**: `SOCK_STREAM` automatically recovers from sender or receiver restarts via reconnect/re-accept, but kernel socket buffers remain volatile (at-most-once delivery on receiver crash).
- **Compile-time mode switch**: Choosing `stream` vs `dgram` via `PROXY_UDS_MODE` / Conan `mode` guarantees all handler binaries in a build agree on the same UDS socket type, while keeping both classes compiled lets `proxy_tests` validate both.

---

## 4. Concrete Examples

### Selecting UDS Mode in CMake or Conan

```bash
# Default (SOCK_STREAM)
cmake --preset debug

# Override to SOCK_DGRAM via CMake
cmake --preset debug -DPROXY_UDS_MODE=dgram

# Override via Conan 2
conan install . -o backend-uds/*:mode=dgram
```

### Direct C++ Usage (Stream Channels)

```cpp
Proxy::Backend::Uds::UdsStreamInputChannel rx("uds_in", "/tmp/example.sock");
Proxy::Backend::Uds::UdsStreamOutputChannel tx("uds_out", "/tmp/example.sock");

std::string jumbo(256 * 1024, 'A');
tx.send(Common::Memory::ByteView(jumbo));

Backend::IngressFrame frame;
auto res = rx.receiveFrame(frame, std::chrono::milliseconds(500));
```

---

## 5. Checklist

- [x] Add `UdsStreamHeader` (`"UDS1"` magic + big-endian `uint32_t` length) in `backend/uds/`
- [x] Split `backend/uds/` into `UdsDgram{Input,Output}Channel` and `UdsStream{Input,Output}Channel`
- [x] Add `PROXY_UDS_MODE` CMake option and `mode` Conan option (`stream` | `dgram`, default `stream`)
- [x] Update `crates/proxy-core` (`FrameBacking::Owned`) and `crates/proxy-uds` (`UnixListener`/`UnixStream` + 8-byte `"UDS1"` header)
- [x] Add Catch2 tests for `UdsStreamHeader`, `UdsDgram*`, and `UdsStream*` (256 KiB jumbo transfer + reconnect) in `test/TestChannels.cpp`
- [x] Update living architecture docs (`docs/architecture/transport-and-channel-abstractions.md`)
