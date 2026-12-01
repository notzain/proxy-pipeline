# 012: Vendored `moodycamel::ConcurrentQueue`, Hot-Path Telemetry & Pooled `InProcRing`

> **Supersedes** the handwritten `SpscQueue`, `MpmcQueue`, and `BoundedMpmcQueue` primitives originally introduced in [003: Lock-Free Queues & `BufferPool`](003-common-lockfree-queues-and-buffer-pool.md), and fixes C++17 fallback races from [006: C++17/C++20 Compatibility Polyfills](006-common-cpp17-compat-polyfills.md).

---

## 1. Overview & Problem Statement

### Why This Change Was Needed
High-throughput proxy pipelines rely on four core hot-path components: worker dispatch queues (`ThreadPoolStrategy`), pooled object reclamation (`ObjectPool`), in-process channel rings (`InProcRing`), and per-batch telemetry (`MetricsRegistry` / `Histogram`). Profiling and code review revealed several structural and correctness issues:

1. **Handwritten Lock-Free Queues Were Harder to Maintain and Slower Under Contention**:
   - Maintaining three bespoke lock-free queue implementations (`MpmcQueue`, `BoundedMpmcQueue`, `SpscQueue`) meant owning subtle memory-ordering code while leaving performance on the table.
   - Under 4–8 worker threads, single shared head/tail ring counters caused cache-line ping-pong across CPU cores.
   - Pulling `concurrentqueue` via Conan also complicated air-gapped/offline builds (`PROXY_CONAN_OFFLINE=ON`), even though `moodycamel/concurrentqueue` is purely header-only.
2. **Concrete Bugs in `SmallSpanBuffer` and C++17 `StopToken`**:
   - `SmallSpanBuffer`'s defaulted move constructor left `m_data` dangling at the moved-from object's stack buffer, and its `std::array<T, N>` unconditionally default-constructed all `N` elements even when only a few slots were used or when spilling to the heap.
   - The C++17 `Common::Compat::StopState` fallback split lifetime across two separate atomics (`m_stopSources` and `m_stopTokens`), creating a double-free race in `check_delete()`, and `~stop_callback()` could destroy a callback while `request_stop()` was still executing it on another thread.
3. **Per-Batch Telemetry Contention (`MetricsRegistry` & `Histogram`)**:
   - `Histogram::observe()` looped over every bucket `>= value`, issuing up to 15 atomic `fetch_add`s per observation.
   - `Detail::dispatchFrames()` and `IHandler::processFrames()` called `MetricsRegistry::instance().counter(...)` / `latencyHistogram(...)` by string name **4 times on every batch**, constructing heap `std::string`s (> SSO) and locking `MetricsRegistry::m_mutex` across all worker threads.
4. **Double-Copy & Per-Message Heap Allocations in `InProcRing`**:
   - `InProcRing` heap-allocated a `std::vector<std::byte>` on every `push()`, and `InProcInputChannel::receiveBatch()` then `memcpy`'d it a second time into a `BufferPool` block and freed the vector.

---

## 2. Architecture & How It Works

### 2.1 Vendored `moodycamel::ConcurrentQueue` & `Common::Queue::QueueTraits`

Instead of adding an external Conan package or `#ifdef` fallback shims, `moodycamel/concurrentqueue` v1.0.5 (`concurrentqueue.h`, `blockingconcurrentqueue.h`, `lightweightsemaphore.h`, `LICENSE.md`) is vendored directly under `common/third_party/moodycamel/` and exposed via `SYSTEM PUBLIC` in `common/CMakeLists.txt` (and packaged in `common/conanfile.py`).

`common/include/common/queue/ConcurrentQueue.hpp` defines Proxy-tuned traits and type aliases:
- **`BLOCK_SIZE = 64`**: Matches Proxy's 64-frame ingress batch size so an entire batch fits inside one contiguous internal block and triggers moodycamel's O(1) atomic block-empty counter.
- **`EXPLICIT_INITIAL_INDEX_SIZE = 128`**: Pre-sizes each explicit producer's block index for up to 8,192 queued elements without resizing.
- **`RECYCLE_ALLOCATED_BLOCKS = true`**: Any burst-allocated blocks are recycled into moodycamel's internal freelist rather than returned to `malloc`/`free`.

```mermaid
flowchart TB
    subgraph Unconstrained ["ThreadPoolStrategy (strictFifo = false)"]
        P0["Poller 0 (ProducerToken 0)"] -->|"try_enqueue_bulk (pre-alloc)"| SQ["BlockingConcurrentQueue<IngressFrame> (4096)"]
        P1["Poller 1 (ProducerToken 1)"] -->|"try_enqueue_bulk (pre-alloc)"| SQ
        SQ -->|"ConsumerToken 0 -> array<IngressFrame, 64>"| W0["Worker 0"]
        SQ -->|"ConsumerToken 1 -> array<IngressFrame, 64>"| W1["Worker 1"]
    end

    subgraph Strict ["ThreadPoolStrategy (strictFifo = true)"]
        PA["Poller C (ProducerToken[0..W-1])"] -->|"FNV-1a(channel, proto, meta) % W"| Q0["Worker 0 Queue (1024)"]
        PA -->|"findContiguousFlowRun()"| Q1["Worker 1 Queue (1024)"]
        Q0 -->|"ConsumerToken -> array<IngressFrame, 64>"| WA["Worker 0"]
        Q1 -->|"ConsumerToken -> array<IngressFrame, 64>"| WB["Worker 1"]
    end
```

Key hot-path mechanics in `core/src/threading/ThreadPoolStrategy.cpp`:
- **Pre-allocated sub-queues**: Both modes instantiate `BlockingConcurrentQueue<IngressFrame>(capacity, explicitProducers, 0)` once `channelCount` is known in `start()`, pre-allocating blocks upfront so steady-state `try_enqueue_bulk` never touches the heap.
- **Explicit Tokens**: Each poller owns a `ProducerToken` (or one per worker queue in strict-FIFO mode) and each worker owns a `ConsumerToken`, eliminating thread-local hash lookups and preserving strict per-producer FIFO ordering.
- **Persistent Per-Worker Drain Buffer**: Each worker keeps a single stack-resident `std::array<Backend::IngressFrame, 64> batchFrames` across loop iterations, avoiding per-drain `SmallSpanBuffer` setup/teardown and resetting only `[0..popped)` after dispatch.
- **Zero Wrapper `seq_cst` Counters**: Occupancy queries for `FlowController` use moodycamel's lock-free `size_approx()` directly instead of maintaining a contended shared counter.

### 2.2 Lock-Free Built-In `MetricsRegistry` & O(log N) `Histogram`

```mermaid
flowchart LR
    W["Worker Threads (4..8)"] -->|"No mutex, no malloc"| BI["MetricsRegistry Built-In Members<br/>(stable addresses across clear())"]
    W -->|"Only if timestampNs > 0"| HIST["Histogram::observe()<br/>(std::lower_bound + 1 atomic fetch_add)"]
    BI -->|"toPrometheus()"| EXP["StatsDExporter / Prometheus"]
    HIST -->|"snapshot() computes cumulative sums"| EXP
```

- **Built-In Stable Members (`core/include/core/telemetry/MetricsRegistry.hpp`)**: High-frequency pipeline metrics (`messages_ingress_total`, `bytes_ingress_total`, `messages_dropped_total`, `dlq_overflow_dropped_total`, queue backpressure counters, and `message_processing_duration_us`) live directly as members on `MetricsRegistry`.
  - Worker threads access them via `noexcept` accessors (`messagesIngressCounter()`, `bytesIngressCounter()`, `messageProcessingLatencyHistogram()`, etc.) with **zero mutexes, zero heap allocations, and zero map lookups**.
  - String-based lookups (`counter(std::string_view)` / `latencyHistogram(std::string_view)`) match built-in names before locking `m_mutex` and use `std::map<..., std::less<>>` for C++17-compatible transparent `std::string_view` lookup on custom metrics.
  - `MetricsRegistry::clear()` resets built-in members in place via `.reset()` so references never dangle.
- **Lazy Clock Reads**: `observeMessageLatencies()` in `core/src/handler/IHandler.cpp` only queries `Common::Compat::nowUtc()` if at least one message in the batch carries a non-zero `timestampNs()`.
- **Single-Bucket `Histogram::observe()` (`core/src/telemetry/Histogram.cpp`)**: Increments only the first bucket whose bound `>= value` via `std::lower_bound` (1 atomic op instead of O(N)), and accumulates cumulative Prometheus bucket counts on the cold `snapshot()` read path.

### 2.3 Zero-Malloc, Single-Copy Pooled `InProcRing`

```mermaid
flowchart LR
    OUT["InProcOutputChannel::send / sendBatch"] -->|"1. acquireBlock() + single memcpy"| POOL["Shared Common::Memory::BufferPool"]
    POOL -->|"PooledFrameBacking"| Q["InProcRing: ConcurrentQueue<IngressFrame>"]
    Q -->|"2. try_dequeue_bulk directly into caller frames[]"| IN["InProcInputChannel::receiveBatch"]
    IN -->|"settle() / ~IngressFrame releases block"| POOL
```

- `InProcBackend` passes its shared `BufferPool` into each `InProcRing` (`backend/inproc/src/InProcRing.hpp`).
- On `push()` / `pushBatch()`, `InProcRing` acquires a pre-allocated block, copies the payload **once**, and enqueues a `Backend::IngressFrame` (`PooledFrameBacking`).
- On `drain(span<IngressFrame>)`, `InProcInputChannel::receiveBatch()` dequeues directly into the caller's `IngressFrame` array—eliminating `StagedPoolWindow`, eliminating the second `memcpy`, and removing 100% of steady-state heap allocations.
- Oversized payloads (`> blockSize`) or temporary burst overflows beyond pool capacity fall back cleanly to `IngressFrame::assignOwned()` so no messages are dropped.
- Member declaration order places `m_pool` **before** `m_queue` so any queued `IngressFrame`s return their blocks before the pool is destroyed.

---

## 3. Design Decisions & Trade-Offs

| Decision | Rationale | Alternatives Considered |
| :--- | :--- | :--- |
| **Vendor `moodycamel/concurrentqueue` in `common/third_party/`** | Header-only (3 files, simplified BSD/Zlib license), works identically in online and offline builds, eliminates `#ifdef` dual-maintenance. | Conan package with `PROXY_USE_CONCURRENTQUEUE` switch (added build-matrix complexity and offline cache friction). |
| **Skip `moodycamel::ReaderWriterQueue`** | Lacks bulk enqueue/dequeue (`enqueue_bulk` / `try_dequeue_bulk`) and is strictly single-producer (unsafe when strict-FIFO has multiple input channels hashing to the same worker). | Separate SPSC library for single-channel strict-FIFO (slower without bulk ops and adds a second queue abstraction). |
| **Unify `ThreadPoolStrategy` on `BlockingConcurrentQueue`** | Eliminates dual queue code paths, uses moodycamel's lightweight semaphore (`wait_dequeue_bulk_timed`) instead of manual sleep loops, and delivers +43% on SHM ThreadPool 4 and +8% on SHM strict-FIFO over the handwritten queues. | Keeping handwritten `SpscQueue` / `MpmcQueue` (harder to maintain, slower under contention). |
| **Direct built-in members on `MetricsRegistry`** | Eliminates 4 global mutex locks and ~5 heap `std::string` allocations per batch while remaining 100% safe across `MetricsRegistry::clear()`. | Function-static `static auto&` caches (dangles after `clear()`), or `std::shared_mutex` (still acquires reader lock + tree search every batch). |
| **Pooled `IngressFrame` handoff in `InProcRing` with owned fallback** | Removes per-message `std::vector` allocation and 2nd `memcpy` while remaining drop-free under unthrottled bursts exceeding `BufferPool::DefaultBlockCount` (4,096) and preserving >64 KB raw payload support. | Rejecting `push()` on pool exhaustion (drops messages during tight-loop producer bursts like benchmarks). |
| **Implicit thread-local producer in `InProcRing::push()`** | `IOutputChannel::send()` / `sendBatch()` can be called concurrently by multiple `ThreadPoolStrategy` worker threads; sharing one `ProducerToken` would be a data race. | Mutex-guarded `ProducerToken` (reintroduces lock contention on multi-worker egress). |

---

## 4. Concrete Examples

### Using `Common::Queue::BlockingConcurrentQueue` with Explicit Tokens
```cpp
#include "common/queue/ConcurrentQueue.hpp"
#include <array>
#include <chrono>

Common::Queue::BlockingConcurrentQueue<int> queue(1024, /*maxExplicitProducers=*/1, /*maxImplicitProducers=*/0);
Common::Queue::ProducerToken ptok(queue);
Common::Queue::ConsumerToken ctok(queue);

std::array<int, 4> in { 1, 2, 3, 4 };
queue.try_enqueue_bulk(ptok, in.data(), in.size());

std::array<int, 64> out { };
const std::size_t n = queue.wait_dequeue_bulk_timed(ctok, out.data(), out.size(), std::chrono::milliseconds(1));
```

### Lock-Free Hot-Path Telemetry Recording
```cpp
#include "core/telemetry/MetricsRegistry.hpp"

auto& registry = Core::Telemetry::MetricsRegistry::instance();
registry.messagesIngressCounter().increment(validCount);
registry.bytesIngressCounter().increment(batchBytes);
registry.messageProcessingLatencyHistogram().observe(durationUs);
```

### Verifying Performance with `proxy_benchmark` (100k Messages, Release)
```bash
./build/gcc16-release/bin/proxy_benchmark --messages 100000 --iterations 3 --strategy shm-threadpool4
./build/gcc16-release/bin/proxy_benchmark --messages 100000 --iterations 3 --strategy shm-threadpool4 --strict-fifo
./build/gcc16-release/bin/proxy_benchmark --messages 100000 --iterations 3 --strategy inproc-threadpool4
./build/gcc16-release/bin/proxy_benchmark --messages 100000 --iterations 3 --strategy inproc-threadpool4 --strict-fifo
```

---

## 5. Tasks / Checklist

- [x] Vendor `moodycamel/concurrentqueue` v1.0.5 under `common/third_party/moodycamel/` and expose as `SYSTEM PUBLIC` in `common/CMakeLists.txt` and `common/conanfile.py`.
- [x] Create `common/include/common/queue/ConcurrentQueue.hpp` with `QueueTraits` (`BLOCK_SIZE = 64`) and remove handwritten `SpscQueue.hpp`, `MpmcQueue.hpp`, and `BoundedMpmcQueue.hpp`.
- [x] Migrate `ThreadPoolStrategy`, `ObjectPool`, and `InProcRing` directly to `Common::Queue::ConcurrentQueue` / `BlockingConcurrentQueue`.
- [x] Fix `SmallSpanBuffer` move semantics, uninitialized inline storage, and `-Wterminate` warning (`common/include/common/memory/SmallSpanBuffer.hpp`).
- [x] Fix C++17 `StopToken` `StopState` refcount double-free and concurrent `~stop_callback()` destruction races (`common/include/common/compat/StopToken.hpp`).
- [x] Optimize `Histogram::observe()` to O(log N) single-bucket atomic increment and add `Histogram::reset()`.
- [x] Add lock-free built-in hot-path metrics to `MetricsRegistry` with transparent `std::string_view` lookup and lazy `nowUtc()` latency sampling.
- [x] Refactor `InProcRing` & `InProcInputChannel` to pass `BufferPool`-backed `IngressFrame`s directly with single-copy handoff and burst/oversized fallback.
- [x] Replace obsolete queue tests with `test/TestConcurrentQueue.cpp` and expand `test/TestTelemetry.cpp`, `test/TestSmallSpanBuffer.cpp`, and `test/TestCommonCompat.cpp`.
- [x] Verify full Catch2 test suite in both C++20 Release and C++17 Debug and benchmark 100k SHM / InProc / UDS pipelines.
- [x] Update living architecture docs in `docs/architecture/` and `README.md`.
