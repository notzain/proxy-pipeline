# System Overview & Core Principles

## 1. Executive Architecture Summary
The Proxy system is a modular, ultra-low-latency message processing and routing framework designed for high-throughput, latency-critical environments (financial order routing, market data processing, protocol conversion, and real-time telemetry).

The architecture is founded on strict **orthogonal separation**: business application logic (message parsing, validation, transformation, filtering, and routing) is completely decoupled from the transport mechanisms (Shared Memory, UDP, Unix Domain Sockets, In-Process ring buffers, or Step-Wise Simulation).

```mermaid
flowchart TB
    subgraph Control_Plane ["Control Plane & Orchestration (Python / Web UI)"]
        FR["frontend_runner.py (Unified Web Studio & Control Plane :8080)"]
        CR["chain_runner.py (Headless Process Supervisor & Topology Resolver)"]
        CB["chain_builder.py / UI (Visual DAG Builder & Schema Validator)"]
        SIM["proxy_runner (Step-wise Simulation Coordinator)"]
        TEL["read_telemetry.py (StatsD Collector & Dashboard)"]
        GEN["send_ingress.py (High-Throughput PCAP / Traffic Gen)"]
    end

    subgraph Handler_Domain ["Handler Domain (Application Business Logic)"]
        H_BASE["IHandler Base Contract"]
        H_INGRESS["UdpIngressHandler"]
        H_VAL["OrderValidationHandler / XmlVerificationHandler"]
        H_ROUTE["RouteHandler / SplitHandler / MergeHandler"]
        H_SG["ScatterHandler / GatherHandler (Fork-Join Inspection)"]
        H_EGRESS["UdpEgressHandler"]
    end

    subgraph Core_Engine ["Core Engine"]
        HR["HandlerRunner (Supervision, Concurrency & Signal Safety)"]
        SIG["PosixSignalManager (Process Signal Ownership & Safety)"]
        EXEC["ExecutionStrategy (Sequential, DedicatedThread, ThreadPool)"]
        CONF["Core::Config::Configuration (Value-Based Store, Ir::Value AST, Valid by Default)"]
        ENV["EnvelopeView, MessageView, & EnvelopeEncoder"]
        IO_MAT["Core::Io (FileType, PayloadFile, PayloadFileMaterializer)"]
        MC["MetadataCatalog (Decentralized Protocol Reflection)"]
        STAT["MetricsRegistry & StatsDExporter"]
    end

    subgraph Transport_Layer ["Transport Layer (backend/*)"]
        BI["backend-interface (IBackend, IInputChannel, IOutputChannel, IngressFrame, StagedPoolWindow)"]
        B_SHM["backend-shm (POSIX Shared Memory IPC)"]
        B_SOCK["backend-socket (UDP with io_uring / kqueue)"]
        B_UDS["backend-uds (Unix Domain Sockets)"]
        B_INP["backend-inproc (Lock-Free In-Memory Queues)"]
        B_SIM["backend-sim (Simulation & Step-wise Hold Sockets)"]
        B_FILE["backend-file (Directory, Batch, & Segmented Log Queues)"]
        B_VEND["backend-vendor (3rd-Party Transport SDK & Leased Views)"]
    end

    subgraph Foundation ["Common Foundation (common/*)"]
        COMPAT["Common::Compat (span, jthread, stop_token, latch, atomic_wait)"]
        MEM["BufferPool, NotNull, Borrow, SmallSpanBuffer, ByteView"]
        HASH["Common::Hash (crc32)"]
        QUEUES["Lock-Free ConcurrentQueue & BlockingConcurrentQueue"]
    end

    Control_Plane -->|Orchestrates processes & topologies| Core_Engine
    Handler_Domain -->|Inherits from| H_BASE
    H_BASE -->|Lifecycle supervised by| HR
    HR --> SIG
    HR -->|Dispatches through| EXEC
    Handler_Domain -->|Exchanges framed envelopes| ENV
    Handler_Domain -->|Reflects protocol headers| MC
    Core_Engine -->|Operates solely through| BI
    BI --> B_SHM
    BI --> B_SOCK
    BI --> B_UDS
    BI --> B_INP
    BI --> B_SIM
    BI --> B_FILE
    BI --> B_VEND
    Core_Engine -->|Relies on primitives| Foundation
    Transport_Layer -->|Relies on primitives| Foundation
```

---

## 2. Core Architectural Pillars

### Pillar I: Transport-Agnostic Handlers
Handlers **never** include concrete backend transport headers (e.g. `SocketInputChannel.hpp` or `ShmRingBuffer.hpp`) and contain **no transport `#ifdef`s**. Instead:
- Handlers interact solely with `Backend::IInputChannel` and `Backend::IOutputChannel` obtained from `backend().createInputChannel()` / `backend().createOutputChannel()`.
- CMake automatically compiles each handler against each backend discovered in the Conan dependency graph, producing distinct executables (`<handler>_<backend>`, e.g., `order_validation_handler_shm` and `order_validation_handler_socket`).
- The same business logic runs identically across independent processes via shared memory, across distributed network nodes via UDP, or inside an interactive browser simulator via `backend-sim`.

### Pillar II: Zero-Allocation Hot Paths
Heap allocation (`malloc`/`new`) on packet ingress paths causes CPU cache thrashing and memory allocator lock contention. The architecture employs zero-allocation primitives:
- **`BufferPool` & `StagedPoolWindow`**: Pre-allocated contiguous memory pools with a 64-bit tagged Treiber free-list and per-channel staging windows that eliminate atomic churn on timeouts or partial batches.
- **`IngressFrame` (`PooledFrameBacking` / `LeasedFrameBacking` / `MappedFileFrameBacking`)**: 64-byte cache-line-aligned descriptors that unify pooled socket/UDS buffers, zero-copy leased slices (`ShmSlot`, `Vendor` SDK, oversized TCP), and memory-mapped files (`MappedFile`) across queues and dispatch.
- **`EnvelopeView` & `MessageView`**: Non-owning span views over raw message bytes (`Enveloped` or `Raw`). Handlers parse payload fields directly in place via `std::string_view` without allocating `std::string`.

### Pillar III: Standardized Wire Framing & Origin Provenance
Messages moving across the pipeline are encapsulated in a binary wire format ([`EnvelopeHeader` & `MessageView`](message-envelope-and-framing.md)):
- **Envelope Header**: 18-byte big-endian header encapsulating magic identifier (`0x5058`, `'PX'`), version, protocol ID, metadata length, payload length, and nanosecond UTC timestamp.
- **Ingress Metadata (`UdpMetadata`)**: When packets enter from an external UDP network, the ingress handler records the origin client IPv4/IPv6 address and port in the envelope metadata.
- **Origin-Preserving Routing**: Subsequent validation and transformation handlers forward the envelope preserving the metadata block intact, enabling egress gateways to reply directly to the original client without database lookups.

### Pillar IV: Pluggable Concurrency Models
Execution is decoupled from handler logic through `HandlerRunner` and `IExecutionStrategy`:
- **`SequentialStrategy`**: Deterministic, single-threaded execution ideal for unit testing, simulation, and strict sequential ordering.
- **`DedicatedThreadStrategy`**: One dedicated polling thread per input channel with lock-free handoff, maximizing throughput for independent streams.
- **`ThreadPoolStrategy`**: A worker thread pool fed by pre-allocated lock-free queues (`Common::Queue::BlockingConcurrentQueue`), executing parallel batch processing for CPU-intensive tasks (e.g. schema verification) in either unconstrained work-stealing or flow-hashed strict-FIFO mode.

### Pillar V: Zero-External-Dependency C++17/20 Portability
The codebase builds by default under C++20 while maintaining strict C++17 compatibility via `Common::Compat`:
- Primitives (`span`, `jthread`, `stop_token`, `latch`, `atomic_wait`) map directly to `std::` under C++20, and fall back to zero-dependency polyfills under C++17.
- Types remain qualified strictly under `Common::Compat::` and are never injected into `namespace std`.

### Pillar VI: Extensible Wire Evolution & Full-Chain Compatibility
As message headers and interfaces evolve across distributed deployments:
- **Framing Versioning**: The binary `EnvelopeHeader` explicitly includes a format version byte, enabling safe protocol dispatch and bounding backward/forward parsing rules.
- **Full-Chain Passthrough Preservation**: Intermediate routing, filtering, or inspection handlers guarantee lossless forwarding—either via zero-copy buffer slicing or by preserving unparsed metadata extensions during re-serialization—preventing older hops from stripping newer metadata from downstream consumers.
- **Tolerant Readers**: Handlers adhere to additive schema evolution with fallback defaults for missing fields and safe omission of unrecognized tags.

---

## 3. High-Level Architectural Decisions

| Decision | Rationale | Alternatives Considered & Rejected |
| :--- | :--- | :--- |
| **Separate Executables per Backend (`<h>_<b>`)** | Eliminates virtual dispatch overhead on transport hot paths and allows minimal container footprints. | Single monolithic binary with dynamic plugin loading (adds dlopen overhead, runtime resolution failures, and larger binary footprints). |
| **Cache-Line Aligned MPMC/SPSC Shared Memory Rings** | Sub-microsecond IPC with zero kernel boundary crossings; separate 64-byte aligned read/write indices and `ShmSlot` sequence counters prevent false sharing while supporting multi-producer/multi-consumer rings. | Unix Domain Sockets (requires kernel mode transitions for every datagram). |
| **Declarative Multi-Process Topologies (`.toml`)** | Clear, version-controlled pipeline configuration decoupled from compiled binaries; reproducible in CI and production. | Hardcoded shell scripts (fragile, platform-dependent, error-prone signal handling). |
| **Unified Web Studio & Decoupled Supervisor** | `frontend_runner.py` provides persistent multi-tool UI lifecycle; `chain_runner.py` focuses purely on headless process supervision and signal handling. | Monolithic runner embedding web servers inside worker processes, killing browser connections on chain restarts. |
| **Interactive Step-Wise Simulation via Hold Sockets** | Allows native C++ binaries to be paused, inspected, and stepped packet-by-packet in a browser UI without modifying production C++ code. | Running in GDB/LLDB (slow, hard to coordinate across 5 simultaneous processes); pure Python mock simulation (fails to test actual C++ binary bugs). |
| **Value-Based Configuration Store (`Core::Config::Configuration`)** | Startup/init configuration prioritizes simplicity, thread-safety, and guaranteed valid states. Value navigation (`get`, `children`) shares internal AST nodes (`std::shared_ptr<Ir::Value>`), while `Backend::IConfig` maintains abstract getters (`getString`, `has`) for vendor SDK adaptability. | Monolithic node-view caching hierarchies with self-referential rebinding (`bindNode`), mutable string/child caches, or complex zero-allocation view gymnastics on cold paths. |

