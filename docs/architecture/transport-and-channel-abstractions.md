# Transport Layer & Channel Abstractions

## 1. Overview & Objectives
The transport layer (`backend/`) defines the communication substrate for the Proxy ecosystem. It abstracts the physical or operating-system-level mechanism of passing binary buffers between handlers, providing:
1. **Interface Segregation**: Clean separation between receiving (`IInputChannel`), sending (`IOutputChannel`), and transport configuration (`IBackend`).
2. **Batch Ingress & Vectorization**: Native support for passing batches of `IngressFrame` descriptors (`PooledFrameBacking` or `LeasedFrameBacking`) to minimize system call overhead and eliminate per-message heap allocations.
3. **Pluggable Transports**: Uniform behavior across Shared Memory (`shm`), Network UDP (`socket`), Unix Domain Sockets (`uds`), In-Process ring buffers (`inproc`), Files (`file`), and Simulation (`sim`).

---

## 2. Core Interfaces

```mermaid
classDiagram
    class IInputChannel {
        <<interface>>
        +name() string_view
        +receiveBatch(frames, timeout) BatchResult*
        +pauseIngress() void
        +resumeIngress() void
        +isIngressPaused() bool
    }

    class IOutputChannel {
        <<interface>>
        +name() string_view
        +send(payload) bool*
        +sendBatch(spans) size_t*
        +isReady() bool
        +waitUntilReady(timeout) bool
    }

    class IConfig {
        <<interface>>
        +getString(key) optional~string~*
        +has(key) bool
        +get~T~(key) optional~T~
        +getOr~T~(key, default) T
    }

    class IBackend {
        <<interface>>
        +configure(config) bool*
        +createInputChannel(name, config) unique_ptr~IInputChannel~*
        +createOutputChannel(name, config) unique_ptr~IOutputChannel~*
    }

    IBackend ..> IInputChannel : creates
    IBackend ..> IOutputChannel : creates
    IBackend ..> IConfig : consumes
    IInputChannel ..> IConfig : configured by
    IOutputChannel ..> IConfig : configured by
```

### `IConfig` & Configuration Abstraction
- **Abstract Configuration Interface**: `Backend::IConfig` exposes pure virtual primitive retrieval (`getString(std::string_view) -> std::optional<std::string>`) and key existence checking (`has(std::string_view) -> bool`).
- **Templated Strong Typing**: Header-level helper templates provide compile-time typed conversion via `get<T>(key)` and `getOr<T>(key, default)` for numeric, boolean, and string primitives.
- **Vendor SDK Adaptability**: Kept deliberately abstract without ties to internal serialization or reflection structures, enabling third-party transport plugins and proprietary vendor SDKs to wrap native configuration structures directly into `IConfig`.
- **Authoritative In-Tree Implementation**: Implemented by `Core::Config::Configuration`, which provides value-based tree navigation (`get()`, `children()`), direct struct reflection (`as<T>()`), and JSON ingestion (`fromJson()`, `fromJsonFile()`).

### `IInputChannel`
- **`receiveBatch(frames, timeout)`**: Populates a span of `IngressFrame` instances in a single polling pass (using `recvmmsg`, `MSG_DONTWAIT` drain loops, or `ShmRingBuffer::popBatch`), returning a strongly-typed `BatchResult`.
- **Backpressure Controls**: `pauseIngress()`, `resumeIngress()`, and `isIngressPaused()` allow `FlowController` hysteresis to throttle upstream polling when downstream queues saturate.
- **Ownership of Name**: Every channel owns its canonical name string view, simplifying metrics reporting and logging.

### `IOutputChannel`
- **`send(payload)`**: Transmits a raw byte span (typically an encoded `MessageEnvelope`).
- **`sendBatch(spans)`**: Vectorized transmission for high-throughput batch bursts.
- **`isReady()` / `waitUntilReady(timeout)`**: Non-blocking downstream liveness probe and bounded startup wait. Buffering/connectionless transports (`shm`, `file`, `inproc`, `socket`) return `true` immediately; `uds` probes kernel `connect()` on the destination `.sock` path so `HandlerRunner` waits for downstream listeners (up to `channel.ready_timeout_ms`, default `2000`) before starting the event loop.

### `IBackend`
- Factory interface responsible for instantiating concrete channel pairs according to configuration keys (e.g. `channel.<name>.path`, `channel.<name>.port`).

---

## 3. Concrete Transport Implementations

```mermaid
graph TD
    subgraph Backends ["Transport Backends (backend/*)"]
        SHM["backend-shm<br/>(POSIX Shared Memory Ring Buffer)"]
        SOCK["backend-socket<br/>(UDP with io_uring / kqueue / POSIX)"]
        UDS["backend-uds<br/>(Unix Domain Socket STREAM / DGRAM)"]
        INPROC["backend-inproc<br/>(Pooled ConcurrentQueue<IngressFrame> Rings)"]
        SIM["backend-sim<br/>(Simulation Interception & Hold Sockets)"]
        FILEB["backend-file<br/>(Directory Polling & File System)"]
        VEND["backend-vendor<br/>(3rd-Party Transport SDK & Leased Views)"]
    end
```

### 1. `backend-shm` (POSIX Shared Memory)
- **Use Case**: Inter-process communication on a single host requiring sub-microsecond latency.
- **Implementation**: Circular ring buffer (`ShmRingBuffer`, header v6) mapped via `ShmMapping` in a single `mmap` file (`/dev/shm` or configured path), anchored by `std::shared_ptr<ShmRingState>` so in-flight `ShmSlotLease` frames outlive ring moves/destruction, with three-tier payload storage:
  - **Inline fast path (`<= 1976` bytes)**: Stored directly inside the cache-aligned 2,048-byte `ShmSlot`.
  - **Out-of-band slab (`1977 .. 65664` bytes)**: Stored in `ShmSlabAllocator` (a lock-free, index-based Treiber free-list embedded in the same `mmap` region) and referenced by `slabIndex` in `ShmSlot`, with zero-copy reclamation via `ShmSlotLease`.
  - **Out-of-band staged files (`> 65664` bytes, `FlagStagedFile`)**: Handled by `ShmStagedStore`, writing a 64-byte refcounted `StagedFileHeader` (`StagedFilePool` for `<= 4 MB` pooled reuse, or hybrid `writev` / `mmap` one-off files above `4 MB`) so multi-MB payloads pass through fixed-size slots without pinning the ring. Settlement of the ring slot is chained into `ShmStagedFileLease::settle()` so staged descriptors remain recoverable if a consumer crashes before finishing.
- **Synchronization**: Lock-free atomic indices (`writeIndex`, `readIndex`, `slabHead`) separated across 64-byte hardware cache lines, coupled with `ShmSignaler` (lock-free `sequence` + `waiters` counters using `SYS_futex` on Linux and adaptive backoff on macOS/POSIX, woken only when `waiters > 0`).
- **Zero-Hot-Path-Cost Crash Recovery (`ShmPeerLock`)**: Sidecar OS advisory locks (`<path>.prod.lock`, `<path>.cons.lock`) let restarted peers detect dead counterparts on cold paths without touching the hot path:
  - *Consumer crash*: A sole restarted consumer replays unsettled in-flight slots (`sequence == pos + 1` prior to `readIndex`) in FIFO order and reclaims their ring slots and slab blocks on settlement.
  - *Producer crash*: Uncommitted write slots (`sequence == pos` in `[readIndex, writeIndex)`) are marked `FlagAbandoned` on producer restart or skipped individually on consumer timeout (`recoverAbandonedWriteSlot()`), preserving all subsequent committed messages.

### 2. `backend-socket` (Network UDP)
- **Use Case**: Cross-host distributed messaging and external gateway ingress/egress.
- **Implementation**: Non-blocking UDP sockets paired with `ISocketPoller`.
- **Multiplexing**: Automatically utilizes Linux `io_uring`, macOS/BSD `kqueue`, or POSIX `recvmmsg` to drain batches of datagrams in a single kernel boundary crossing.

### 3. `backend-uds` (Unix Domain Sockets)
- **Use Case**: Simple, approachable local inter-process communication with OS filesystem socket paths and no raw memory mapping.
- **Implementation**: Compile-time selectable (`PROXY_UDS_MODE` in CMake / `mode` option in Conan, defaulting to `stream`) between:
  - **Stream mode (`UdsStreamInputChannel` / `UdsStreamOutputChannel`, default)**: `AF_UNIX` `SOCK_STREAM` framed with an 8-byte `UdsStreamHeader` (`"UDS1"` magic + big-endian `uint32_t` length). Supports arbitrary payload sizes up to 4 GiB on macOS and Linux (`BufferPool` fast path for `<= 64 KiB`, lease-owned `uds:stream(heap)` fallback for larger frames) with automatic reconnect/re-accept on peer restart.
  - **Datagram mode (`UdsDgramInputChannel` / `UdsDgramOutputChannel`)**: `AF_UNIX` `SOCK_DGRAM` using `StagedPoolWindow` and `receivePooledSocketBatch` (subject to OS datagram limits such as macOS `net.local.dgram.maxdgram`).

### 4. `backend-inproc` (In-Process Queues)
- **Use Case**: High-speed monolithic benchmarking or single-process deployment where multi-process isolation is not required.
- **Implementation**: Direct in-memory `IngressFrame` handoff over `InProcRing` (`Common::Queue::BlockingConcurrentQueue<Backend::IngressFrame>`) backed by the backend's shared `Common::Memory::BufferPool`. Producers copy once into a pooled block and consumers dequeue directly into `receiveBatch()` frames (honoring the receive timeout via `wait_dequeue_bulk_timed()`) with zero steady-state heap allocations; oversized (> 64 KB) or burst-overflow payloads fall back seamlessly to `IngressFrame::assignOwned()`.

### 5. `backend-sim` (Interactive Simulation)
- **Use Case**: Step-by-step interactive visual simulation and deterministic trace testing.
- **Implementation**: Emits exact `MessageResult` events over `/tmp/proxy_sim_events.sock` and diverts forwarded messages into channel-specific hold sockets (`/tmp/proxy_sim_hold_<channel>.sock`), allowing the Python coordinator to pause and step traffic.
- **Synthetic Injection & Generator Decoupling**: Because simulation communication is mediated via Unix datagram sockets expecting standard `MessageView` framing, the simulation control plane can inject dynamically-framed messages directly into hold storage on demand without requiring custom transport C++ logic in generator handlers like `dummy_send`.

### 6. `backend-file` (Directory / File Queue)
- **Use Case**: Offline debugging, audit recording, crash-recoverable spooling, and file-based ingestion via watched directories (`file.path`, `channel.<name>.path`, defaulting to `/tmp/proxy_file_<name>`) with three transport modes (`file.mode`, `channel.<name>.mode`: `"log"` default, `"batch"`, or `"file"`).
- **Implementation**:
  - **Shared I/O & Watching**: Channels hold a persistent `UniqueFd` for the target directory and perform zero-allocation `openat` / `read` / `write` / `renameat` / `unlinkat` operations, with `Common::Memory::ObjectPool`-recycled lease contexts and `StagedPoolWindow<64>`. `FileInputChannel` uses an OS-native `FileDirectoryWatcher` (`kqueue` `EVFILT_VNODE` on macOS/BSD, `inotify` on Linux) and caches discovered entries in `m_pendingFiles` to avoid repeated `O(N)` directory scans.
  - **Log mode (`"log"`, default)**: `FileLogWriter` appends CRC32-protected (`Common::Hash::crc32`) `PXLG` records (`LogRecordHeader` + payload) sequentially via `writev()` into `log_<id>.seg`, sealing (`0xFFFFFFFF` sentinel) and rolling to a new segment at `file.segment_size_bytes` (default `16 MiB`). `FileLogReader` performs a single batched `pread()` into a shared `LogChunkBacking` (slicing zero-copy spans, or page-aligned read-only `mmap` for oversized records `> 256 KiB`), tracks per-consumer recovery state in `cursors/<consumer_id>.cur` (`LogCursorHeader` `PXCR` ping-pong 2-slot `pwrite()`), advances the high-water mark via `Lease::Ops::batchSettler`, rewinds on `Settlement::Release`, and unlinks sealed segments once all consumers advance past them.
  - **Batch mode (`"batch"`)**: `FileOutputChannel::sendBatch()` packs $N$ length-prefixed frames into a single `PXSG` `.seg` segment file via `writev()` (single `send()` writes a 1-frame `.seg`). `FileInputChannel` validates the `PXSG` header, slices the segment into $N$ zero-copy `IngressFrame`s sharing a refcounted `SegmentLeaseState`, unlinks the `.seg` once all frames settle, and re-emits individual `Settlement::Release` payloads as 1-frame `.seg` files so acked siblings are never duplicated.
  - **File mode (`"file"`)**: Writes one `.dat` file per message. Files up to the `BufferPool` block size (`65664` bytes by default) are read into `BufferPool` blocks, while oversized files are zero-copy memory-mapped via `Common::Io::MappedFile::fromFd` (`MappedFileFrameBacking`). `Ack` / `Reject` unlinks the file from disk, whereas `Release` preserves it for redelivery.

### 7. `backend-vendor` (3rd-Party Transport SDK & Leased Views)
- **Use Case**: Proprietary vendor SDK integration with mandatory settlement and opaque message lifecycles.
- **Implementation**: Leverages out-of-band `Backend::Lease` inside `IngressFrame` (`LeasedFrameBacking`). Supports zero-copy in-memory payload slices, consuming-forward semantics without intermediate copies, and lock-free Treiber free-list `BufferPool` sharing via `IBackend`.

---

## 4. Architectural Trade-offs & Decisions

| Transport | Latency | Throughput | Process Isolation | Operational Complexity |
| :--- | :--- | :--- | :--- | :--- |
| **`shm`** | **< 1 µs** | **> 10M msg/s** | Process Isolated | Requires shared memory segment management (`/dev/shm`). |
| **`inproc`** | **< 200 ns** | **> 20M msg/s** | Monolithic (Single Process) | None (memory managed within process). |
| **`socket`** | **5 – 15 µs** | **~ 1-2M msg/s** | Distributed (Network) | Requires UDP port allocation and network tuning. |
| **`uds`** | **2 – 6 µs** | **~ 3-5M msg/s** | Process Isolated | Requires filesystem socket cleanup on crash. |
| **`sim`** | **N/A (Stepped)** | **Stepped** | Multi-Process / Stepped | Requires Python simulation server. |
| **`vendor`** | **SDK-Dependent** | **SDK-Dependent** | SDK-Isolated | Proprietary settlement semantics and lease management. |

