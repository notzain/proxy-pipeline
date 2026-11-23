# Running Issues & Engineering Backlog

This document is the single consolidated backlog of active issues, tactical workarounds, remaining architectural gaps, and unimplemented roadmap items across the C++ and Rust implementations.

---

## 1. Active Tooling & Configuration Issues

### 1.1 Studio Binary & Preset Resolution (Tactical Workaround)
- **Problem**: `proxyctl run` requires `--preset` (`-p`) or `--bin-dir` (`-B`), but the Studio Web UI (`/` and `/builder/`) has no built-in build-preset selector, requiring `proxyctl studio` to forward `--bin-dir` / `--preset` into `tools/studio/frontend_runner.py` and child `proxyctl run` invocations.
- **Target Architecture**:
  - **Version-Driven Auto-Resolution**: Locate and run handler binaries from the Conan 2 package cache or local builds based on requested handler versions in chain configurations.
  - **Studio UI Preset Picker**: Add a dynamic build preset / binary directory selector in the Web UI control deck.

### 1.2 Schema Discovery in Decoupled / Monorepo Transitions
- **Problem**: `tools/proxy_runner/schema_validator.py` still discovers handler schemas by globbing `handler/*/handler.schema.json` using local monorepo path assumptions, which breaks when `proxyctl` is extracted or third-party handlers are imported.
- **Target Architecture**: Implement Tier 3 discovery by querying Conan 2 package metadata (`conan cache path <handler>/<version>`) to read `res/handler.schema.json`.

---

## 2. Remaining C++ & Rust Architectural Gaps

### 2.1 `backend-shm` 1,976-Byte Payload Cap
- **Problem**: `EnvelopeHeader` supports frames up to `MaxEnvelopeFrameBytes` (`65535`), but `ShmSlot` in `backend/shm/include/backend/shm/ShmRingBuffer.hpp` (and its Rust counterpart in `crates/proxy-shm`) hardcodes a `1976`-byte payload array (`sizeof(ShmSlot) == 2048`). Payloads exceeding `1976` bytes cannot be sent over SHM.
- **Target**: Support larger or variable/chunked SHM payloads (or an out-of-band large-payload slab) without breaking the fixed-slot fast path.

### 2.2 Rust Backpressure & Flow Control Unwired
- **Problem**: `InputChannel::pause_ingress` in `crates/proxy-core/src/channel.rs` is an unwired default no-op, and `ChannelRegistry` / `FlowController` hysteresis (80%/50% watermarks) is not yet implemented in Rust.
- **Target**: Wire `FlowController` watermark feedback from Rust output channels and worker queues to `InputChannel::pause_ingress()` / `resume_ingress()`.

### 2.3 Rust Typed Metadata (`ProtocolMetadata`)
- **Problem**: C++ provides compile-time `MetadataTraits<T>` and runtime `MetadataCatalog` reflection, whereas Rust (`crates/proxy-core`) only exposes raw `&[u8]` slices via `EnvelopeView::metadata()`.
- **Target**: Add a `ProtocolMetadata: FromBytes + IntoBytes + Immutable` trait and typed helpers (`metadata_as::<T>()`, `pack_typed(...)`) using `zerocopy`.

### 2.4 C++ Interface `const`-Correctness & Strategy Ownership
- **Problem**:
  - `IHandler::onMessageReceived`, `onBatchReceived`, `step`, and `IOutputChannel::send` / `sendWithStatus` / `sendBatch` (`backend/interface/include/backend/channel/IOutputChannel.hpp`) are non-`const`, even though worker threads invoke them concurrently.
  - `ChannelRegistry` retains ownership of `IInputChannel` and passes non-owning references to execution strategies, rather than transferring exclusive ownership of each `IInputChannel` to its poller thread at `start()`.
- **Target**: Mark concurrent handler/egress methods `const` and transfer `IInputChannel` ownership to the active `IExecutionStrategy` during `start()`.

### 2.5 Endian-Safe Wire Wrapper Types in C++
- **Problem**: `Backend::EnvelopeHeader` (`backend/interface/include/backend/message/EnvelopeHeader.hpp`) stores raw integer fields under `#pragma pack(push, 1)` and relies on manual byte-order conversion helpers.
- **Target**: Wrap big-endian wire fields in `be_u16` / `be_u32` / `be_u64` value types so host-endian vs. wire-endian mismatches are caught at compile time.

### 2.6 Single-Binary vs. `<handler>_<backend>` Build Matrix
- **Problem**: Both C++ and Rust generate separate `<handler>_<backend>` binaries even though handlers dispatch through `IBackend` / `IInputChannel` / `IOutputChannel` virtual interfaces (or Rust trait objects) at runtime.
- **Target**: Evaluate consolidating into a single binary per handler with runtime `--backend` / per-channel backend selection, enabling mixed-backend handlers without relay processes.

---

## 3. Unimplemented Feature & Infrastructure Roadmap

### 3.1 Distributed Tracing & W3C Trace Context (`EnvelopeHeader` V2)
- Expand `EnvelopeHeader` (V2, 43 bytes) with 128-bit `traceId`, 64-bit `spanId`, and `traceFlags` (W3C Trace Context), propagate spans across `IHandler` / `HandlerRunner`, and add an OTLP trace exporter.

### 3.2 Standardized Dead Letter Queue (DLQ) Envelope
- Define a universal `DeadLetterHeader` / `DeadLetterEnvelope` (error code, timestamp, failed handler, reason, and offending payload) for structured forensic capture and replay on the reject channel.

### 3.3 Additional Transports & Zero-Copy Serialization
- **TCP/TLS Backend (`backend/tcp`)**: Formal `IBackend` transport plugin with length/delimiter framing and optional TLS 1.3 (currently TCP only exists as `Core::Net` ingress/egress handlers).
- **Kernel-Bypass Ingress (`backend/af_xdp`)**: Linux `AF_XDP` UMEM ring integration directly into `Common::Memory::BufferPool`.
- **Zero-Copy Binary Serialization**: Integrate FlatBuffers or Cap'n Proto into `Core::Serialization` for allocation-free payload traversal.

### 3.4 Operational Control, Quality Gates & Cloud-Native Packaging
- **Dynamic Configuration Hot-Reloading**: Background control thread (`SIGHUP` / local UDS control socket) in `HandlerRunner` for live log-level and route updates.
- **Continuous Fuzzing (`test/fuzz/`)**: `libFuzzer` + ASan/UBSan targets for `EnvelopeHeader`, framing parsers, and JSON/XML deserializers.
- **CI Benchmark Regression Gates**: Automated latency/throughput regression checks wired into CI.
- **Kubernetes Operator & Helm Packaging**: `ProxyPipeline` CRD and Helm chart automating `/dev/shm` mounts and IPC namespace sharing.

---

## 4. Postponed

### 4.1 Unified Configuration & Runtime Error Propagation (Lua Validation)
- **Problem**: Validation is split between C++ `onConfigure()` and `handler.schema.json` in `proxyctl` / Studio, and JSON Schema cannot validate complex grammars (e.g., `ConditionExpressionParser` or embedded Lua).
- **Status**: **Postponed** until handler repository decoupling is finalized. Prototype and specs are preserved on branch `feat/unified-config-validation-lua` and documented in `docs/features/handler/019-unified-config-validation-and-runtime-diagnostics.md`.
