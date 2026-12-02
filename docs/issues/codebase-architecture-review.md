# Proxy C++ Codebase Architectural Review

A cross-layer audit of the C++ codebase (`common/`, `log/`, `backend/`, `core/`, `handler/`, and `cmake/`).

> [!NOTE]
> **What Works Well**
> - **Handler–Backend Decoupling Holds:** Across all 16 C++ handlers, there are zero `#ifdef PROXY_BACKEND_*` guards or concrete `backend/<transport>/` includes.
> - **Hot-Path Awareness:** Core primitives like `BufferPool`'s tagged Treiber free-list, `StagedPoolWindow`, and `moodycamel::ConcurrentQueue` show strong intent toward zero-allocation ingress.
>
> The issues below focus on where the implementation contradicts those goals, leaks abstractions, introduces UB/concurrency hazards, or reinvents libraries that are either already linked or better sourced externally.

---

## 1. Critical Bugs & Undefined Behavior Uncovered During Review

Before refactoring architecture, several latent UB and concurrency defects warrant immediate attention:

| Severity | Component | Location | Defect |
| :--- | :--- | :--- | :--- |
| **Critical** | `Result<T, E>` | `common/include/common/types/Result.hpp#L133-L163` | `unwrap() &&` / `unwrapErr() &&` return `T&&` into a temporary `std::optional` returned by value from `Variant::get() &&` — **instant dangling reference / UAF**. |
| **Critical** | `IConfig` | `backend/interface/include/backend/IConfig.hpp#L102-L116` | `IConfig::get<std::string_view>()` returns a `string_view` into a local temporary `std::string` from `getString()` — **instant UAF**. |
| **Critical** | `LuaCondition` | `handler/route_handler/src/LuaCondition.cpp#L63-L200` | Single `sol::state` mutated inside `const noexcept matches()` with **zero locking** (crashes under `ThreadPoolStrategy`); per-message lambdas capture local stack variables by reference (stack UAF if stashed in Lua); unsandboxed VM (`dofile`/`loadfile`) with no instruction-count hook. |
| **Critical** | `XmlSchemaValidator` | `handler/xml_verification_handler/src/XmlSchemaValidator.cpp#L138-L180` | `thread_local` caches raw `xmlSchemaPtr` + `xmlSchemaValidCtxtPtr`. Freeing the validator leaves `validCtxt` dangling; pointer reuse (ABA) or thread exit validates/frees against freed memory. |
| **Critical** | `VendorInputChannel` | `backend/vendor/include/backend/vendor/VendorInputChannel.hpp#L56`, `backend/vendor/src/VendorRelayNode.cpp#L83-L85` | `VendorRelayNode` holds a raw `ObjectPool*` to a value member of `VendorInputChannel`. Destroying the channel while any `Lease` is in flight on a worker thread is a **UAF** (unlike `ShmSlotLease`, which keeps a `shared_ptr`). |
| **Critical** | `AtomicWait` (C++17) | `common/include/common/compat/AtomicWait.hpp#L72-L142` | macOS uses private SPI `__ulock_wait` with 32-bit `UL_COMPARE_AND_WAIT` while allowing 64-bit atomics (upper 32 bits ignored); both macOS & Linux allow `< 4`-byte atomics (`bool`, `uint8_t`), reading out-of-bounds adjacent bytes. |
| **High** | `IBackend` & `ChannelRegistry` | `backend/interface/include/backend/IBackend.hpp#L29-L30`, `backend/interface/src/channel/ChannelRegistry.cpp#L100-L102` | Both have defaulted move ops, yet `ChannelRegistry` holds `IBackend& m_backend` and installs `[this]` lambdas on output channels — moving either leaves **dangling references**. |
| **High** | `StatsDExporter` | `core/src/telemetry/StatsDExporter.cpp#L127-L190` | Sends cumulative Prometheus counters as StatsD `|c` deltas on every flush → **quadratic counter inflation**. |
| **High** | `RouteConfig` | `handler/route_handler/include/RouteConfig.hpp#L100-L132` | Failed expression parse silently falls through to `TextCondition("", Contains, 1)`, turning a rule typo into a **silent catch-all**. |
| **High** | `GatherHandler` | `handler/gather_handler/src/GatherHandler.cpp#L85-L117` | Rejecting split 0 erases state without a tombstone, so split 1 creates a new entry and leaks RAM until timeout; `1u << splitIdx` is UB if `splitIdx >= 32`. |
| **High** | `OrderValidationHandler` | `handler/order_validation_handler/src/OrderValidationHandler.cpp#L216-L238` | `onMessageReceivedFast` calls `pugixml::load_buffer_inplace()` (inserts `\0` into buffer) and forwards the **NUL-corrupted payload** downstream; all 6 order parsers omit `ptr == end` on `from_chars`, accepting `<quantity>5abc</quantity>`. |
| **High** | `KqueueSocketPoller` | `common/src/net/KqueueSocketPoller.cpp#L44-L60` | Caches a single `m_registeredSocketFd` and never `EV_DELETE`s; if a closed FD number is reused by the OS, `EV_ADD` is skipped and `kevent()` hangs until timeout. |
| **High** | `InProcBackend` | `backend/inproc/src/InProcBackend.cpp#L68` | Defines `createBackend()` inside `namespace Proxy::Backend::InProc` instead of `namespace Backend`, breaking link-time resolution. |

---

## 2. Wonky Architecture & Structural Anti-Patterns

### 2.1 Build System & "Zero Virtual Dispatch" Contradiction
- **Recompiling every handler 5–7× from scratch:** `cmake/ProxyBackends.cmake#L126-L148` runs `add_executable(${target_exec} ${ARG_SOURCES})` inside the backend loop. Every handler's `.cpp` files are recompiled once per backend instead of compiling once into an `OBJECT`/`STATIC` library and linking per backend.
- **Unfulfilled architectural premise:** `docs/architecture/system-overview.md#L119` justifies generating `<handler>_<backend>` executables to *"eliminate virtual dispatch overhead on transport hot paths"*, yet handlers still dispatch through virtual `IInputChannel`/`IOutputChannel` pointers without LTO/devirtualization. You pay the build-time and CI-matrix cost of N×M binaries without getting static dispatch.

### 2.2 `core/`: Over-Engineered Config/IR, Polling Shutdown, and Misplaced Modules
- **Double-DOM Config & Serialization Pipeline:** `core/src/serialization/json/JsonFormat.cpp#L9-L103` parses JSON into `nlohmann::json`, deep-copies it into a custom `Ir::Value` AST, and copies it *again* into C++ structs. `Ir::Value::ObjectType` (`core/include/core/serialization/ir/Value.hpp#L17`) lacks transparent `std::less<>`, allocating a `std::string` on every lookup, and stores both `std::string` and non-owning `std::string_view` (where `Value(const char*)` creates dangling-view traps).
- **Broken `Configuration::set()` & Non-Movable `ConfigSection`:** `core/src/config/Configuration.cpp#L171-L254` deep-copies the entire AST on every `set()`, uses `const_cast`, and resets `m_node = m_root.get()` (silently discarding sub-node focus). Meanwhile, `core/include/core/config/ConfigItem.hpp#L29-L36` registers `this` with `ConfigSection`, making all config structs non-copyable/non-movable, and `core/src/config/ConfigSection.cpp#L22-L29` serializes flat dotted keys that `Configuration::get()` cannot reload.
- **Polling Threads & Exclusive Signal Lockout:** `core/src/handler/HandlerRunner.cpp#L254-L267` spawns a dedicated `jthread` sleeping every `10ms` solely to poll `m_stopRequested` and `PosixSignalManager::isShutdownRequested()`. `core/src/handler/PosixSignalManager.cpp#L16-L86` throws `std::logic_error` if two runners exist in one process, and marks `release()` `noexcept` while locking a mutex and logging.
- **Prometheus-Text Scraping Inside `StatsDExporter`:** `core/src/telemetry/StatsDExporter.cpp#L119-L193` calls `m_registry.toPrometheus()` and parses the text back into StatsD UDP datagrams (1 UDP packet per metric line, uninterruptible `sleep_for` thread) because `MetricsRegistry` lacks a snapshot/visitor API.
- **Silent Strategy Hangs & Races:** `core/src/threading/DedicatedThreadStrategy.cpp#L50-L52` and `core/src/threading/ThreadPoolStrategy.cpp#L429-L431` never clear `m_running` when channels close/fail (hanging `HandlerRunner::wait()` forever). `ThreadPoolStrategy` also calls `flowControllers[i]->update()` concurrently from multiple channel pollers without synchronization (`core/src/threading/ThreadPoolStrategy.cpp#L215`).
- **God-Base `IHandler` & Boilerplate Topology Inheritance:** `core/src/handler/IHandler.cpp#L100-L113` mixes lifecycle, dispatch, DLQ diversion, telemetry, and reaches directly into `PooledFrameBacking::pool->releaseBatch()`. Five topological subclasses (`PipelineHandler`, `SourceHandler`, `SinkHandler`, `FanInHandler`, `FanOutHandler`) exist solely to check channel cardinality and expose unchecked `noexcept` dereferences of nullable `ObserverPtr`s.
- **Misplaced Simulation & Transport Code in `core/`:** `core/simulation/` (`SimulationBackend`, `Mock*Channel`, `PcapReader`/`PcapWriter`) and `core/net/` (`Tcp*Channel`, `Udp*Channel`) are compiled into production `libcore` instead of living in `backend/sim/` and `backend/socket/`.

### 2.3 `backend/`: Leaky Interfaces, `Shm` Over-Engineering & Broken Invariants
- **Broken `ChannelRegistry` Backpressure & Unimplemented Ingress Pause:** `backend/interface/src/channel/ChannelRegistry.cpp#L213-L236` resumes ingress as soon as *any* single output clears throttle in a fan-out topology (no active-throttler refcount). Worse, **zero** concrete `IInputChannel` implementations actually check `isIngressPaused()` in `receiveBatch()`.
- **Broken `IngressFrame` `const`-Correctness & Settlement:** `backend/interface/include/backend/message/IngressFrame.hpp#L137-L196` makes `m_backing` `mutable` so `settle()`/`ack()`/`reject()` can mutate `const` objects, and `backend/interface/src/message/IngressFrame.cpp#L108-L122` clears `Pooled`/`MappedFile` backings on `settle()` while leaving `LeasedFrameBacking` pointing at reclaimed memory.
- **Inconsistent Envelope Contract Across Transports:** Base `IOutputChannel::send(MessageView)` auto-wraps raw payloads, `InProcOutputChannel` silently drops envelopes/metadata if `envelopeBytes > blockSize` (`backend/inproc/src/InProcOutputChannel.cpp#L24-L34`), and `InProcRing` guesses `Raw` vs `Enveloped` by comparing `size > blockSize` (`backend/inproc/src/InProcRing.cpp#L17-L19`).
- **`Shm` 3-Tier Complexity & Failure Modes:**
  - `backend/shm/src/ShmRingBuffer.cpp#L258-L315` allocates slab blocks / writes Tier-3 staged files to `/dev/shm` **before** checking ring space — under backpressure, `backend/shm/src/ShmOutputChannel.cpp#L39-L64` retries in a loop, creating and unlinking files on every failed attempt.
  - `backend/shm/src/ShmOutputChannel.cpp#L200-L203` returns early on fast-path `pushBatch`, bypassing `FlowController` and backpressure notifications.
  - Peer crashes permanently leak slab blocks (`backend/shm/src/ShmSlabAllocator.cpp#L50-L97`) and `ShmSignaler::waiters` (`backend/shm/src/sync/ShmSignaler.cpp#L48-L57`); startup cleanup deletes active pooled files older than 5 minutes (`backend/shm/src/ShmStagedStore.cpp#L306-L319`).
- **`Vendor` Dead Backpressure & `File` Heap Churn:** `backend/vendor/src/VendorInputChannel.cpp#L18` constructs `ObjectPool` with default `allowOverflow = true`, so its backpressure branch (`lines 63-69`) is dead code. `backend/file/src/FileInputChannel.cpp#L187-L214` acquires a zero-alloc `BufferPool` block and immediately heap-allocates `new FileLeaseContext` to wrap it.

### 2.4 `common/` & `log/`: Defeated `io_uring`, Global Lock Logging, Broken C++17 Compat
- **`IoUringSocketPoller` Is Slower Than `poll()`:** `common/src/net/IoUringSocketPoller.cpp#L25-L310` submits 1 SQE per `receive()`, waits, and on timeout submits a cancel SQE + reaps 2 CQEs (2–4 syscalls/packet), has no multishot recv or buffer rings, implements `receiveBatch()` via `::recvmmsg(MSG_DONTWAIT)`, and lacks deleted copy ops on a raw `new`/`delete` `RingImpl*`.
- **Global Mutex + Sync Flush on Every Debug Log:** `log/src/Log.cpp#L9-L110` serializes all threads on `g_loggerMutex` across blocking I/O, double-locks `spdlog`'s `_mt` sinks, and sets `flush_on(spdlog::level::debug)` on all 4 sinks. `log/src/JsonLogSink.cpp#L125-L128` emits double-fractional timestamps under `fmt` v12 (`...03.123456.123Z`) and `log/include/log/JsonValueWriter.hpp#L71-L103` emits invalid JSON for `NaN`/`Inf`, control chars, and unescaped fallback types.
- **Broken C++17 Compatibility Contract:** Despite `AGENTS.md §1`, C++17 builds are broken by `#include <bit>` in `common/include/common/io/WireFormat.hpp#L3` and `core/src/telemetry/Histogram.cpp#L4`, C++20 template lambdas in `log/include/log/LogMacros.hpp#L229`, `[[unlikely]]` in `log/src/Log.cpp#L78`, `Jthread::get_token()` vs `std::jthread::get_stop_token()` mismatch (`common/include/common/compat/Jthread.hpp#L122`), and `Variant` inheriting from `std::variant` (breaks C++17 `std::visit`).
- **`MappedFile::write()` `SIGBUS` Hazard:** `common/src/io/MappedFile.cpp#L114-L126` uses `ftruncate` + `mmap` + `memcpy`, crashing with `SIGBUS` on `ENOSPC` and unlinking pre-existing files on failure.

### 2.5 `handler/`: Copy-Paste Boilerplate, Rogue Thread Pools & Benchmarking Museums
- **16× Copy-Pasted `main.cpp` (~630 LOC):** Every handler duplicates CLI parsing, backend creation, and `HandlerRunner` setup — with drift (15 handlers never null-check `createBackend()`, `route_handler` diverges on CLI args and `std::cerr`).
- **Rogue Thread Pool in `XmlVerificationHandler`:** `handler/xml_verification_handler/src/XmlVerificationHandler.cpp#L41-L174` embeds a 135-line spin-before-park `BatchPool` inline in the `.cpp` that fights `IExecutionStrategy`, deadlocks if a task throws, and permanently parks up to 7 leaked threads when external concurrency is detected.
- **Benchmarking Museum in `OrderValidationHandler`:** `handler/order_validation_handler/include/OrderValidationHandler.hpp#L53-L181` exposes 10 `parseOrder*` and 3 `validateOrder*` methods with `PROXY_HAS_*` `#ifdef`s in its public header, while production only calls the slowest path.
- **Redundant Handlers & Hot-Path Allocations:** `DummyReceiveHandler` is a literal copy-paste of `PrintHandler` (both format full hex dumps per message even when Debug logging is off); `SplitHandler`, `MergeHandler`, and `GatherHandler` emit `PROXY_LOG_INFO` on every packet; `ScatterHandler` allocates a `std::vector` per message; `RouteHandler` allocates an `unordered_map` per batch; `TcpEgressHandler` marks messages `Consumed` before sending and silently drops the rest on error (`handler/tcp_egress_handler/src/TcpEgressHandler.cpp#L85-L102`).

---

## 3. Hard Coupling, Layering Violations & Global State

```mermaid
flowchart LR
    subgraph Intended_DAG ["Intended Clean DAG"]
        direction TB
        L1[log] --> C1[common] --> B1[backend-interface] --> K1[core] --> H1[handlers]
    end
    subgraph Actual_Leaks ["Observed Layering Violations"]
        direction TB
        LOG["log/JsonValueWriter.hpp"] -.->|"forward-declares Core::Serialization::TypeTraits"| CORE["core/"]
        BI["backend/interface/PooledSocketReceive + IngressFrame"] -.->|"raw int fd, ISocketPoller, BufferPool*, MappedFile"| OS["OS / concrete backings"]
        CORE2["core/CMakeLists.txt (PUBLIC)"] -.->|"leaks nlohmann_json, pugixml, XercesC"| ALL["every handler & tool"]
        BE["backend/*/Backend.cpp"] -.->|"overwrites process-global Proxy::Log::init()"| GLOG["Global Log Singleton"]
        HR["core/HandlerRunner.cpp"] -.->|"mutates Proxy::Log, reads std::getenv, hardcodes StatsDExporter"| GLOB["Global State"]
    end
```

Key coupling hotspots:
1. **Inverted `log/` → `core/` dependency:** `log/include/log/JsonValueWriter.hpp#L10-L27` hardcodes `::Core::Serialization::TypeTraits` inside the lowest-level library.
2. **Transitive library leakage from `core/`:** `core/CMakeLists.txt#L38-L46` and `core/conanfile.py#L37-L51` export `nlohmann_json`, `pugixml`, and `XercesC` as `PUBLIC` / `transitive_headers=True`, leaking them into every handler and tool. Similarly, `common/CMakeLists.txt#L34-L37` exports `common/third_party` (`moodycamel`) as `PUBLIC`.
3. **Simulation hooks baked into `IBackend`:** `backend/interface/include/backend/IBackend.hpp#L62-L82` (`tracksMessageResults`, `onMessageResult`, `onHandlerStarted`) exist exclusively for `SimBackend`; all other 6 backends inherit no-ops.
4. **Hand-rolled RTTI via `Lease` internals:** `backend/interface/include/backend/memory/Lease.hpp#L69-L74` exposes `void* context()` and `settler()` function pointers so `VendorOutputChannel` and `ShmStagedStore` can down-cast via function-pointer equality.
5. **POSIX/transport leakage in `backend-interface` & `common`:** `backend/interface/include/backend/net/PooledSocketReceive.hpp#L18-L23` couples the abstract backend interface to raw `int socketFd` and hardcoded batch size 64; `common/include/common/net/DatagramSender.hpp#L7-L8` leaks `<sys/socket.h>` into public headers; `common/include/common/memory/BufferPool.hpp#L22-L23` hardcodes datagram/preamble sizing (`65664`).
6. **Global Singletons Everywhere:** `MetricsRegistry::instance()` (with 8 domain-specific counters hardcoded as members), `Proxy::Log` global mutex/sink overwritten by both `IBackend::configure()` and `HandlerRunner::configure()`, `PosixSignalManager` global owner, `ShmStagedStore` process-global mmap cache, and `MetadataCatalog::instance()` (unprotected `unordered_map` + broken `PROXY_REGISTER_METADATA` macro that pastes `##__LINE__` literally and drops `TcpMetadata` due to static-lib stripping).
7. **Protocol & Framing Duplication:** `PortCondition` hardcodes `UdpMetadata` + `ntohs()` (`handler/route_handler/src/PortCondition.cpp#L14-L19`) instead of using `MetadataCatalog`; `TcpIngressConfig`/`TcpEgressConfig` duplicate framing enums, config fields, and factory switches while including concrete `LengthFramingParser.hpp` in public headers; `Socket*`/`Uds*`/`Sim*` duplicate `sendmmsg`, `AF_UNIX` setup, and hand-rolled JSON emission (despite `backend-sim` already linking `nlohmann::json`).

---

## 4. Better Design Patterns vs. Current Implementations

| Area | Current Implementation | Better Design Pattern |
| :--- | :--- | :--- |
| **Handler `main.cpp` (16×)** | Copy-pasted 40-line `main()` in every handler with divergent null-checks and CLI args | Single `Core::Handler::runHandlerMain<HandlerT>(argc, argv)` template in `core/handler/` + compile handler sources once as `OBJECT` library in `ProxyBackends.cmake` |
| **Backend Discovery** | Fragile `[[gnu::weak]] Backend::createBackend()` link-time symbol (broken in `InProcBackend`, strong in `VendorBackend`) | **Explicit Factory Registry** (`BackendRegistry::create(name)`) or DI in `main`, enabling multi-backend processes (e.g. UDP ingress → SHM egress) |
| **Simulation Tracing** | `Sim`-only hooks on `IBackend` + `SimInputChannel`/`SimOutputChannel` duplicating UDS + manual JSON | **Decorator / Observer**: inject an optional `IMessageObserver` into `HandlerRunner` (or wrap `UdsBackend` in a `TracingBackend` decorator) |
| **Shutdown & Signals** | Exclusive-owner `PosixSignalManager` + 10ms polling `m_shutdownThread` in `HandlerRunner` | **Event-Driven `SignalHub`** (`signalfd` / self-pipe / `sigwait` thread) triggering multi-subscriber RAII `stop_source` guards — deletes `m_shutdownThread` |
| **Telemetry & Exporters** | `HandlerRunner` hardcodes `StatsDExporter` scraping `toPrometheus()` text from global `MetricsRegistry::instance()` | **Dependency-Injected `MetricsRegistry&` + `IMetricsExporter` + Visitor/Snapshot API**; track per-exporter counter deltas for StatsD `|c` and batch MTU-sized UDP packets |
| **Handler Hierarchy** | `IHandler` God-base + 5 topological subclasses (`Pipeline`, `Source`, `Sink`, `FanIn`, `FanOut`) | **Composition over Inheritance**: extract `FrameDispatcher` (settlement/DLQ/metrics) and a composable `ChannelBindings` validator; move `settleBatch()` onto `IngressFrame` |
| **Config & `ConfigSection`** | Intrusive `this`-registering `ConfigItem<T>` (non-movable structs, broken `toIr()`) + `Ir::Value` double-DOM | **Declarative Value Structs** (`config.get<MyConfig>("egress")`) backed directly by `nlohmann::json` (or `glaze`), immutable config after load |
| **Logging Sinks & Traits** | 4 Pimpl sinks duplicating `mirrorToConsole`, global mutex over I/O, `log/` forward-declaring `Core` traits | **Customization Point (`Proxy::Log::FieldSerializer<T>`)** specialized by `core/`, native `spdlog` multi-sink/async logger, immortalized Meyer's singleton + atomic `shared_ptr` swap |
| **Route Conditions** | Pointer-chasing `unique_ptr<IRouteCondition>` heap tree + legacy `RoutePattern` + unsynchronized `LuaCondition` | **Flat `Variant` Arena / Compiled Predicates** + explicit `AlwaysTrue` (no silent empty-string fallback); **thread-local sandboxed `sol::state`** with reusable userdata + `lua_sethook` |
| **Gather Correlation** | Global mutex + 250ms O(N) full-map sweep + missing rejection tombstone | **Tombstone State + Bounded Capacity + FIFO Expiry `std::deque`** (O(expired) eviction) or `boost::multi_index_container` |
| **Channel Backpressure** | Single boolean toggle in `ChannelRegistry` (breaks fan-out) + unimplemented `pauseIngress()` | **Per-Input Active-Throttler Refcount/Bitset** in `ChannelRegistry`, actually honored by `IInputChannel::receiveBatch()` / poller loop |
| **Ownership & Views** | Inheriting from `std::span` / `std::variant`; raw `ObjectPool*` in `ObjectHandle`/`VendorRelayNode`; `mutable` `IngressFrame` | **Composition + Free Helpers** (`asBytes`, `readPod<T>` via `memcpy`); `shared_ptr<PoolState>` anchor (matching `ShmRingState`); non-`const` `IngressFrame::settle()` |

---

## 5. Handwritten Code → Trusted C++ Library Replacements

### High-ROI Replacements (Already Linked or Drop-In Conan Packages)

| Handwritten Code | Where | Why Replace | Recommended Library |
| :--- | :--- | :--- | :--- |
| **`Result<T, E>` & `Variant<Ts...>`** | `common/include/common/types/` | UAF in `Result::unwrap() &&`, breaks C++17 `std::visit`, lacks `Result<void, E>` | **`tl::expected`** (`tl-expected` on Conan) + raw **`std::variant`** |
| **Custom `Ir::Value` AST + `JsonFormat` + `ConfigSection` + `EnumTraits`** | `core/serialization/ir/`, `core/config/` | Double-DOM copy, `set()` sub-node bug, non-movable config structs, ~1,000+ LOC | **`nlohmann::json`** directly (already linked!) + **`magic_enum`** — or **`glaze`** (C++20 compile-time reflection, zero intermediate DOM) |
| **Hand-rolled JSON writers in `log/` & `backend/sim/`** | `log/include/log/JsonValueWriter.hpp`, `backend/sim/src/SimInputChannel.cpp#L68-L122`, `backend/sim/src/SimOutputChannel.cpp#L42-L95` | Invalid JSON on `NaN`/`Inf`/control chars, unescaped channel/handler names, double-fraction timestamps | **`nlohmann::json`** (already linked in `core` & `backend-sim`!) or **`glaze`** / **`yyjson`** for hot-path NDJSON |
| **`SmallSpanBuffer<T, N>`** | `common/include/common/memory/SmallSpanBuffer.hpp` | Stores both inline array AND `std::vector` simultaneously, fixed-size only | **`boost::container::small_vector`** or **`absl::InlinedVector`** |
| **`Borrow<T>` & `ObserverPtr<T>`** | `common/include/common/memory/` | Surprising `Borrow::operator==` address semantics; UB in `ObserverPtr::operator<` | **`gsl::not_null<T*>`** (`gsl-lite` on Conan) + `std::reference_wrapper<T>` |
| **`ObjectPool<T>`** | `common/include/common/memory/ObjectPool.hpp` | Individual heap `unique_ptr`s (poor cache locality), UAF on pool destruction, counter race | **`std::pmr::synchronized_pool_resource`** (C++17 standard!) or **`boost::object_pool`** |
| **`Common::Compat` Polyfills** | `common/include/common/compat/` | Broken Darwin/Linux `AtomicWait`, `Jthread` API mismatch, `<bit>` include bug (~1,000 LOC) | **`josuttis/jthread`** + **`tcbrindle/span`** — or drop C++17 fallback if CMake 4.0 / C++20 is already the baseline |
| **3 XML Libraries (`pugixml` + `libxml2` + `XercesC`) & 6 Order Parsers** | `core/serialization/xml/`, `handler/order_validation_handler/` | 405 LOC UTF-16 Xerces boilerplate, static destruction crash, `from_chars` trailing-junk bug in all 6 | Consolidate on **`pugixml`** (DOM/fast parsing) + **`libxml2`** (only inside `xml_verification_handler` for XSD) and link `PRIVATE`ly; drop `XercesC` |
| **Custom `MetricsRegistry` + `StatsDExporter`** | `core/telemetry/` | Counter-inflation bug, Prometheus-text re-parsing, uninterruptible sleep thread | **`prometheus-cpp`** or **`opentelemetry-cpp`** (keep thin hot-path atomics bridged via `Collectable` / `ObservableInstrument`) |
| **Directory Polling Loops (`20ms` / `50ms`)** | `backend/file/src/FileInputChannel.cpp#L142-L255`, `handler/file_ingress_handler/src/FileIngressHandler.cpp#L44-L88` | Constant disk polling, unbounded `m_forwardedFiles` leak, fragile batch abort | **`efsw`** (cross-platform `inotify`/`kqueue`/`FSEvents`) |
| **`PcapReader` / `PcapWriter`** | `core/simulation/` | IPv4/UDP-only custom binary parser compiled into production `libcore` | **`libpcap`** or **`PcapPlusPlus`** (and move out of `core/`) |
| **Numeric Parsing in `IConfig` & `XmlScalarParser`** | `backend/interface/src/IConfig.cpp#L16-L96`, `core/src/serialization/xml/XmlScalarParser.hpp#L41-L52` | Trailing garbage accepted, `std::size_t` compile error on macOS, `strtoll` OOB read on non-NUL `string_view` | **`fast_float`** (for `float`/`double`) + strict `std::from_chars` (`ptr == end`) |
| **Expression Lexer/Parser (428 LOC) & `BatchPool` (135 LOC)** | `handler/route_handler/`, `handler/xml_verification_handler/` | Uncaught `stoi` exceptions, no recursion limit; `BatchPool` deadlocks on throw & fights `IExecutionStrategy` | Compile route DSL to **`sol2`/Lua** (or **`cel-cpp`**); delete `BatchPool` and use **`ThreadPoolStrategy`** (or **`oneTBB`**) |
| **Manual Hex Dump Loop & `spdlog` Wrappers** | `PrintHandler`, `DummyReceiveHandler`, `log/` | Duplicated per-byte `fmt::format` even when Debug off; double-locked Pimpl sinks | **`spdlog::to_hex`** + native **`spdlog`** async/multi-sink (or **`quill`** for ultra-low-latency structured logs) |

### Strategic Architecture-Level Replacements (Evaluate Against Latency & Ops Goals)

| Handwritten Subsystem | Trade-Off & Recommendation |
| :--- | :--- |
| **`backend/shm/` (~1,900 LOC)** | Custom MPMC ring + slab allocator + futex signaler + 3-tier `/dev/shm` file staging has crash-leak and PID-reuse hazards. **Replace with Eclipse iceoryx / iceoryx2** (crash-safe zero-copy SHM loans for arbitrary payload sizes, no staged-file hacks) or **Aeron** if you want production-grade IPC without maintaining a custom SHM kernel. |
| **`common/net/` + `backend/{socket,uds,sim}/` (~2,500 LOC)** | Duplicated `recvmsg`/`recvmmsg`/`sendmmsg`, raw `int` fds, broken `kqueue` FD reuse, and a 1-SQE `io_uring` wrapper slower than `poll()`. **Replace with standalone Asio / `Boost.Asio`** for portable UDP/UDS/TCP/signals, *or* if keeping a thin `recvmmsg` hot path, delete the broken 1-SQE `io_uring` wrapper (until real multishot + buf_ring is built) and unify shared POSIX datagram helpers. |
| **`EnvelopeHeader` + Host-Endian Metadata `memcpy`** | Header is big-endian while metadata structs are host-endian `memcpy`d. Use **`Boost.Endian`** if keeping the 22-byte fixed wire header, or **FlatBuffers / Cap'n Proto** if you want schema-evolved zero-copy envelopes across heterogeneous hosts/languages (especially since you also have Rust `*_rs` handlers). |

### What to **Keep** (Genuinely Justified Handwritten Code)
- **`Common::Memory::BufferPool`** — Lock-free tagged Treiber slab with single-CAS batch acquire/release is well-matched to packet ingress (fix eager 268 MB zero-init, add RAII lease, remove domain constants).
- **`Common::Queue::ConcurrentQueue`** — Thin wrapper over `moodycamel::ConcurrentQueue` (just consume via Conan or make `third_party` `PRIVATE`).
- **`Common::Io::UniqueFd` & `WireFormat`** — Tiny, zero-overhead RAII/endianness utilities (add self-reset guard to `UniqueFd`; remove `<bit>` and fix `Common::Io` namespace in `WireFormat`).
- **`Common::Types::StrongType`** — Clean 65-LOC zero-overhead wrapper (add `std::hash` and relational operators).

---

## 6. Suggested Refactoring Roadmap

1. **Phase 1 — Fix Immediate UB, Crashes & Silent Corruption (1–2 days):**
   - Fix `Result::unwrap() &&` UAF, `IConfig::get<string_view>()` UAF, `LuaCondition` thread-safety/UAF, `XmlSchemaValidator` TL ABA/UAF, `VendorRelayNode` pool lifetime (`shared_ptr`), `IBackend`/`ChannelRegistry` move safety, `StatsDExporter` counter delta bug, `RouteConfig` silent catch-all fallback, `GatherHandler` tombstone/bitshift UB, `InProcBackend` namespace linkage, and `KqueueSocketPoller` FD-reuse bug.
2. **Phase 2 — De-Couple & Prune Build/Header Bloat (2–4 days):**
   - Switch `ProxyBackends.cmake` to compile handlers once into `OBJECT` libraries; extract `runHandlerMain<T>()`; remove `PUBLIC` `nlohmann_json`/`pugixml`/`XercesC` leakage from `core/CMakeLists.txt`; invert `log/` → `core/` trait; move `core/simulation/` out of `libcore`; delete `XmlVerificationHandler::BatchPool`, `DummyReceiveHandler`, and `OrderValidationHandler`'s benchmark methods.
3. **Phase 3 — Replace High-Maintenance Handwritten Foundations (1–2 weeks):**
   - Swap `Result`/`Variant`/`SmallSpanBuffer`/`ObserverPtr`/`Borrow` onto `tl::expected`, `std::variant`, `small_vector`, `gsl::not_null`.
   - Collapse `Configuration`/`Ir::Value`/`ConfigSection` directly onto `nlohmann::json` (or `glaze`) + `magic_enum`.
   - Refactor `log/` onto native `spdlog` async/multi-sink with RFC-8259 JSON; refactor `HandlerRunner` + `PosixSignalManager` onto event-driven `SignalHub` + `IMetricsExporter` (`prometheus-cpp` / OTel).
4. **Phase 4 — Transport Layer Modernization (Strategic):**
   - Decide whether to adopt **iceoryx2** (also has native Rust bindings for your `*_rs` handlers!) for SHM IPC, **Asio** for UDP/UDS/TCP/signals, and **FlatBuffers/Cap'n Proto** for cross-language C++/Rust wire envelopes.
