# Memory Management & Lock-Free Concurrency Primitives

## 1. Overview & Problem Statement

### Why It's Needed
In low-latency proxy environments handling burst traffic (e.g., 1,000,000+ packets/sec), traditional C++ dynamic memory management (`std::vector`, `std::string`, `malloc`/`free`) and thread synchronization primitives (`std::mutex`, `std::condition_variable`) introduce severe bottlenecks:
- **Heap Contention**: Dynamic memory allocation requires synchronizing across threads via allocator bucket locks, introducing unbounded latency spikes.
- **Cache Invalidation & False Sharing**: Multiple CPU cores updating adjacent memory addresses in the same 64-byte hardware cache line causes repeated bus cache-coherence flushes (MESI protocol).
- **Context Switches**: Mutex contention forces the operating system to park threads, causing expensive kernel context switches (taking 1,000 to 5,000 nanoseconds per block).

### The Solution
The `common/` and `backend/interface/` libraries provide a high-performance foundation of **zero-allocation memory pools** and **lock-free concurrency primitives**:
- **`BufferPool`, `StagedPoolWindow`, & `IngressFrame`**: Fixed-block slab allocator with a 64-bit tagged Treiber free-list avoiding heap allocations and ABA races on ingress hot paths.
- **`Common::Queue::ConcurrentQueue` & `BlockingConcurrentQueue`**: Vendored `moodycamel/concurrentqueue` v1.0.5 (`common/third_party/moodycamel/`) configured via Proxy-tuned `QueueTraits` (`BLOCK_SIZE = 64`, block recycling enabled, explicit producer/consumer tokens).
- **Safe RAII & Stack-First Primitives**: `SmallSpanBuffer`, `NotNull`, `Borrow`, `ObserverPtr`, and `UniqueFd` providing compile-time ownership guarantees without shared-pointer overhead.

---

## 2. Memory Pool Architecture (`BufferPool`, `StagedPoolWindow` & `IngressFrame`)

```mermaid
flowchart TD
    subgraph Pool ["BufferPool (Pre-allocated Contiguous Memory)"]
        B0["Block 0 (65,664 B)"]
        B1["Block 1 (65,664 B)"]
        B2["Block 2 (65,664 B)"]
        BN["Block N-1 (65,664 B)"]
    end

    subgraph State ["64-bit Tagged Treiber Free-List (32b ABA Tag + 32b Index)"]
        FREE["std::atomic<uint64_t> m_head + atomic m_nextFree[]"]
    end

    subgraph Window ["Per-Channel StagedPoolWindow"]
        W["StagedSlot[0..MaxBatch] (zero churn on timeouts)"]
    end

    subgraph UserFrames ["In-Flight Ownership"]
        F1["IngressFrame (PooledFrameBacking, Block 0)"]
        F2["IngressFrame (PooledFrameBacking, Block 1)"]
    end

    Pool --- State
    State -->|acquireBlock| W
    W -->|assignFrame| F1
    W -->|assignFrame| F2
    F1 -->|settle / ~IngressFrame: release| State
```

### Key Characteristics:
- **Contiguous Allocation**: Memory is allocated once during initialization as a single contiguous block, eliminating memory fragmentation.
- **Lock-Free & ABA-Safe Acquisition**: Acquiring a `ClaimedBlock` uses a 64-bit atomic head packing a 32-bit ABA tag and 32-bit block index, preventing ABA corruption under concurrent poller/worker contention.
- **Zero-Churn Staging via `StagedPoolWindow`**: Each `IInputChannel` stages up to `MaxBatch` blocks in a private window and only refills slots actually consumed by `receiveBatch()`, avoiding atomic pops/pushes on timeouts or partial batches.
- **Deterministic Lifetime via `IngressFrame` (`PooledFrameBacking`)**: Destroying, resetting, or settling an `IngressFrame` automatically returns its `blockIndex` to `BufferPool`.

---

## 3. Lock-Free Queue Primitives (`Common::Queue`)

Intra-process thread pipelining (`ThreadPoolStrategy`), pooled object reclamation (`ObjectPool`), and in-process transport rings (`InProcRing`) are built directly on vendored `moodycamel/concurrentqueue` v1.0.5 exposed via `common/include/common/queue/ConcurrentQueue.hpp`:

```mermaid
flowchart LR
    subgraph Queue ["BlockingConcurrentQueue<T, QueueTraits>"]
        subgraph Producers ["Per-Producer Lock-Free Sub-Queues"]
            PT0["ProducerToken 0 -> Block[64] ring"]
            PT1["ProducerToken 1 -> Block[64] ring"]
        end
        subgraph FreeList ["Recycled Block Freelist"]
            FL["Pre-allocated blocks (RECYCLE_ALLOCATED_BLOCKS = true)"]
        end
        subgraph Consumers ["Consumers (ConsumerToken)"]
            CT0["Worker 0: wait_dequeue_bulk_timed(64)"]
            CT1["Worker 1: wait_dequeue_bulk_timed(64)"]
        end
    end

    Producers --> Consumers
    FreeList -.-> Producers
```

1. **Per-Producer Sub-Queues & Explicit Tokens**:
   - Instead of all producers contending on a single shared ring tail, moodycamel gives each `ProducerToken` its own independent lock-free sub-queue. This eliminates cross-core cache-line ping-pong while preserving strict per-producer FIFO ordering.
2. **Proxy-Tuned `QueueTraits`**:
   - `BLOCK_SIZE = 64` aligns directly with Proxy's 64-frame ingress batch size, allowing an entire batch to live in one contiguous block and use O(1) atomic block-empty tracking.
   - `EXPLICIT_INITIAL_INDEX_SIZE = 128` and `RECYCLE_ALLOCATED_BLOCKS = true` pre-size block indices and recycle burst-allocated blocks without calling back into the OS allocator.
3. **Lightweight Semaphore Blocking (`BlockingConcurrentQueue`)**:
   - Workers use `wait_dequeue_bulk_timed()` backed by moodycamel's lightweight spin-before-sleep semaphore, delivering instant wakeups under burst traffic without spinning CPU cores when idle.

---

## 4. RAII Memory & Ownership Primitives

- **`Common::Memory::SmallSpanBuffer<T, N>`**:
  Stack-backed buffer using aligned uninitialized raw storage (`alignas(T) std::byte[sizeof(T) * N]`) so only the requested `count` elements are constructed inline (**zero** inline element constructions on heap spill), with safe move semantics that never leave `m_data` dangling.
- **`Common::Memory::NotNull<T*>`**:
  A non-nullable pointer wrapper guaranteeing at compile-time and debug-assertion time that a pointer cannot be null, eliminating defensive null checks in inner loops.
- **`Common::Memory::ObserverPtr<T>`**:
  Represents non-owning, non-dangling pointer references to long-lived objects (e.g. channel references in handlers).
- **`Common::Memory::Borrow<T>`**:
  Explicit move-only reference token enforcing borrowing semantics without copy overhead.
- **`Common::Memory::ByteView` & `Common::Memory::MutableByteView`**:
  High-performance, zero-allocation wrappers over contiguous byte memory, offering safe sub-slicing and conversion to `std::string_view` without heap allocation.
- **`Common::IO::UniqueFd`**:
  Strict RAII wrapper for POSIX file descriptors (`int fd`). Automatically invokes `close()` on destruction, preventing descriptor leaks on socket or file errors.

