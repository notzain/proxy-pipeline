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
- **`SpscQueue` & `MpmcQueue`**: Hardware cache-line aligned (`alignas(64)`) circular ring queues with power-of-two bitmask indexing.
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

## 3. Lock-Free Queue Primitives

### Single-Producer Single-Consumer Queue (`SpscQueue`)
Used for intra-process thread pipelining (such as feeding `ThreadPoolStrategy` workers from an I/O polling thread):

```mermaid
flowchart LR
    subgraph SpscRing ["SpscQueue<T, Capacity = 4096>"]
        subgraph HeadBlock ["Head Line (alignas 64)"]
            HEAD["std::atomic<size_t> m_head (Producer Write)"]
        end
        subgraph TailBlock ["Tail Line (alignas 64)"]
            TAIL["std::atomic<size_t> m_tail (Consumer Read)"]
        end
        subgraph Storage ["Contiguous Slot Array [Capacity]"]
            SLOT0["Slot 0"]
            SLOT1["Slot 1"]
            SLOTN["Slot 4095"]
        end
    end

    HeadBlock --> Storage
    TailBlock --> Storage
```

1. **Strict False-Sharing Elimination**:
   - `m_head` (modified by producer) and `m_tail` (modified by consumer) are declared with `alignas(64)` and separated by cache-line padding. A write by the producer never invalidates the consumer's cache line.
2. **Power-of-Two Fast Indexing**:
   - Queue capacity is statically enforced to be a power of two (`Capacity & (Capacity - 1) == 0`).
   - Wrapping indices avoids expensive division/modulo CPU instructions:
     $$\text{slotIndex} = \text{head} \ \& \ (\text{Capacity} - 1)$$
3. **Atomic Wait / Notify Wakeup**:
   - Integrated with `Common::Compat::atomic_wait` and `atomic_notify_one` using monotonic sequence numbers, ensuring instant thread wakeups on enqueue without busy-spinning CPU cores when the pipeline is idle.

---

## 4. RAII Memory & Ownership Primitives

- **`Common::Memory::SmallSpanBuffer<T, N>`**:
  Stack-backed buffer for up to `N` elements with automatic heap fallback only when a batch exceeds `N`, keeping hot-path batch dispatch allocation-free.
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

