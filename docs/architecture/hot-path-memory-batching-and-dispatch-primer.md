# Hot-Path Memory, Batching, Queues, and Dispatching Primer

This guide explains **how and why** Proxy's hot path works the way it does—specifically focusing on `IngressFrame`, `FrameBacking`, batching, `StagedPoolWindow`, and multi-threaded worker queues.

---

## 1. The Big Picture: Why Isn't This Just `read() -> handle() -> send()`?

In a naive server, handling a message looks like this:

1. Allocate a `std::vector<std::byte>` on the heap.
2. Call `recv()` to read 1 packet from the OS kernel.
3. Pass the vector to a handler function.
4. Free the vector.

At low rates that works fine. At **hundreds of thousands of messages per second**, three things kill performance:

- **Heap allocations (`new` / `malloc`)** take locks or traverse allocator free-lists on every message.
- **System calls (`recv` / `send`)** cross from user-space into the OS kernel and back on every single packet.
- **Data copies (`memcpy`)** waste CPU cycles and evict useful data from CPU caches.

Proxy's hot path is designed around one goal: **move a batch of messages from transport -> queue -> handler -> egress with zero heap allocations, minimal syscalls, and zero unnecessary copies.**

```mermaid
flowchart LR
    T["Transport (UDS / SHM / Socket / Vendor)"] -->|"receiveBatch()"| IF["IngressFrame[N] (64B each, FrameBacking)"]
    IF -->|"Optional: BlockingConcurrentQueue"| D["Detail::dispatchFrames()"]
    D -->|"Dense valid MessageView[]"| H["IHandler::processFrames()"]
    H -->|"onBatchReceived()"| OUT["IOutputChannel::sendBatch()"]
    H -->|"Dropped"| DLQ["Reject Channel (DLQ)"]
    H -->|"settleFrames()"| S["Ack / Reject -> returns BufferPool block or settles Lease"]
```

---

## 2. Memory & Ownership: Why `MessageView` Needs `IngressFrame` and `FrameBacking`

### `MessageView` Is Just a Magnifying Glass
`Backend::MessageView` (`backend/interface/include/backend/message/MessageView.hpp`) is **non-owning**. It only holds byte spans (`Common::Compat::span<const std::byte>`) pointing to the header, metadata, and payload. It does not know *where* those bytes live or *how* to free them.

That creates a lifetime problem: **who owns the memory while the `MessageView` is in flight—especially if a poller thread hands the message off to a worker thread?**

### `IngressFrame` Is the Ownership Envelope
`Backend::IngressFrame` (`backend/interface/include/backend/message/IngressFrame.hpp`) is the **64-byte (`alignas(64)`) move-only descriptor** that travels alongside or wraps the bytes from the moment a transport receives them until the handler finishes processing them.

- **Why `alignas(64)`?** Modern CPUs load memory in 64-byte cache lines. Aligning `IngressFrame` to 64 bytes prevents *false sharing* when two CPU cores touch adjacent slots in an array or ring buffer.
- **Why `FrameBacking` (three ownership models)?** Different transports get their memory in fundamentally different ways:

| Backing Type | Used By | How Memory Is Obtained | What Happens on `settle()` / Destruction |
| :--- | :--- | :--- | :--- |
| **`PooledFrameBacking`** | `socket`, `uds`, `inproc`, `file`, `tcp` | Transport acquires a pre-allocated block from `BufferPool` (via `StagedPoolWindow` on sockets/UDS, or directly inside `InProcRing::push()`), writes incoming bytes once, and hands the frame downstream. | Returns `blockIndex` directly back to `Common::Memory::BufferPool` (no `Lease` indirection). |
| **`LeasedFrameBacking`** | `shm`, `vendor`, `tcp` (> 64 KB) | Transport *already* owns the memory (e.g., an `ShmSlot`, a cached `shm_pool_*` mapping, a Vendor SDK buffer, or a moved oversized `std::vector`). No copy is made into a `BufferPool`. | Invokes the `Lease` callback (`SettlerFn` + optional `DeleterFn`) to release the slot/refcount/buffer. |
| **`MappedFileFrameBacking`** | `shm` (one-off `FlagStagedFile`), `file_ingress_handler` | Transport maps an out-of-band file via `Common::Io::MappedFile` (`mmap`) when payloads exceed `BufferPool` / `ShmSlabAllocator` limits. | Invokes optional `Lease` (e.g., decrementing `StagedFileHeader::refCount` and unlinking if 0) and unmaps `MappedFile`. |

### Why `StagedPoolWindow` Exists
Suppose a poller calls `receiveBatch()` asking for up to 32 packets, and **0 packets arrive** (timeout) or only **2 packets arrive**.

If the channel acquired 32 blocks from the lock-free `Common::Memory::BufferPool` before every `receiveBatch()` and returned the unused 30 blocks afterward, it would perform **60 wasted atomic CAS operations** on every partial batch or timeout.

`Backend::StagedPoolWindow` (`backend/interface/include/backend/memory/StagedPoolWindow.hpp`) solves this:

1. Each `IInputChannel` owns a private `StagedPoolWindow` (no locks needed because each channel is polled by at most one thread).
2. `prepare(targetCount)` only acquires enough blocks to top the window back up to `targetCount`.
3. If 0 packets arrive, **0 blocks are consumed and 0 atomics run on the next call**.
4. If `K` packets arrive, `take` / `assignFrame` moves ownership of only those `K` blocks into `IngressFrame` (`PooledFrameBacking`), leaving the remaining `targetCount - K` blocks staged in place.

### Why `Lease` Uses Raw Function Pointers Instead of `std::function`
`Backend::Lease` (`backend/interface/include/backend/memory/Lease.hpp`) stores `{ void* context, SettlerFn, DeleterFn }`. Using `std::function` or `std::shared_ptr` could heap-allocate per message; `Lease` is a flat 3-pointer value type with **zero heap allocation**, and its destructor automatically settles with `Settlement::Release` if a frame is dropped early or an exception is thrown.

### Why `BufferPool` Packs a 32-Bit Tag + 32-Bit Index (The ABA Problem)
`Common::Memory::BufferPool` (`common/include/common/memory/BufferPool.hpp`) stores its lock-free free-list head as a single 64-bit atomic (`m_head = packHead(tag, index)`):

- **The ABA trap**: Suppose Thread A starts `acquireBlock()`, sees `head` pointing to block `5` (`next = 9`), and gets preempted right before its `compare_exchange_weak`. While Thread A is paused, Thread B pops `5`, pops `9`, and pushes `5` back (`5` now points to something else!). If `m_head` only stored `index = 5`, Thread A would wake up, see `5` at the head, succeed its CAS, and corrupt the free-list by setting `head = 9`.
- **The fix**: Every push/pop increments the upper 32-bit `tag`, so Thread A's CAS sees `(oldTag, 5) != (newTag, 5)` and safely retries.

### How `SmallSpanBuffer<T, N>` Avoids Heap Allocations on Variable-Size Batches
A `std::vector` always heap-allocates, while a fixed `std::array<T, 128>` fails if a batch has 200 items. `Common::Memory::SmallSpanBuffer<T, N>` (`common/include/common/memory/SmallSpanBuffer.hpp`) keeps `N` elements inline on the stack (**0 heap allocations** for normal batches) and only spills to a heap vector if `size > N`. This is how `Detail::dispatchFrames`, `IHandler::processFrames`, and `IHandler::forwardSelectedBatchTo` stay allocation-free.

---

## 3. Why Batching Is Much More Than a `for` Loop

If batching were just `for (i = 0; i < N; ++i) handle(msg[i])`, it wouldn't need special infrastructure. In Proxy, batching is end-to-end across **three** stages:

### Stage 1: Batched Ingress (Amortizing Kernel & Atomic Overhead)
- `IInputChannel::receiveBatch(frames, timeout)` lets transports fetch up to `frames.size()` messages in a single pass (`recvmmsg` on Linux sockets, `MSG_DONTWAIT` drain loops, or `ShmRingBuffer::popBatch`).
- **One** wait/epoll/futex wake-up processes an entire burst instead of paying syscall overhead per packet.

### Stage 2: Partial Validation & Index Mapping in `Detail::dispatchFrames`
Suppose `receiveBatch()` returns 32 `IngressFrame`s, and **frame #7 has a corrupt `EnvelopeHeader`**.

You have two conflicting requirements:
1. The handler (`onBatchReceived`) expects a **dense, contiguous span of valid `MessageView`s** so it doesn't have to check `if (valid)` on every item.
2. `IHandler::processFrames()` still needs to **settle all 32 original `IngressFrame`s**—rejecting frame #7 immediately and settling the remaining 31 based on what the handler returns (`Forwarded`, `Consumed`, or `Dropped`).

`Detail::dispatchFrames()` (`core/src/threading/MessageDispatcher.cpp`) solves this without heap allocation using two stack-backed `Common::Memory::SmallSpanBuffer<..., 128>` arrays:

1. Iterate through `frames[0..N)`.
2. If `frames[i].resolveMessageView()` fails: call `frames[i].reject()` immediately and increment drop metrics.
3. If valid: append the `MessageView` to `views` and record its original index `i` in `validIndices`.
4. Pass `(frames, validIndices, messagesSpan)` to `IHandler::processFrames()`.
5. After `onBatchReceived()` fills `resultsSpan` (one `MessageResult` per valid message), `settleFrames()` uses `validIndices[k]` to settle `frames[validIndices[k]]` with `Ack` or `Reject` (and diverts `Dropped` messages to `m_rejectChannel`).

### Stage 3: Batched Egress (`forwardSelectedBatchTo`) & Auto-Framing
When a handler filters or routes a batch of 32 messages and 19 of them go to the same output channel, calling `output.send()` 19 times wastes syscalls. `IHandler::forwardSelectedBatchTo()` (`core/src/handler/IHandler.cpp`) gathers those 19 `MessageView`s into a contiguous `SmallSpanBuffer<MessageView, 128>` and calls `channel.sendBatch()` once so the transport can use vectorized I/O (e.g., `sendmmsg`).

#### `PayloadFormat::Raw` vs. `Enveloped` & Auto-Framing on Egress
An `IInputChannel` can emit either `PayloadFormat::Enveloped` (already prefixed with an 18-byte `EnvelopeHeader`) or `PayloadFormat::Raw` (e.g., raw datagrams or Vendor SDK payloads). In `backend/interface/src/channel/IOutputChannel.cpp`, `packAndDispatch` checks `message.isEnveloped()`: if the message is `Raw`, `IOutputChannel::send(const MessageView&)` automatically packs an 18-byte `EnvelopeHeader` onto a 4 KB stack buffer (`EnvelopeEncoder::packInto`) before transmitting, so downstream hops always receive valid wire frames without handlers having to care.

---

## 4. Threading & Shared Queues: From One Thread to `ThreadPoolStrategy`

Proxy provides three `IExecutionStrategy` implementations (`core/src/threading/`):

| Strategy | Thread Model | When to Use |
| :--- | :--- | :--- |
| **`SequentialStrategy`** | 1 thread loops over all input channels, dispatches batches, and schedules `handler.step()` inline via `StepAction` (clamping poll timeouts to the next due deadline). | Simplest, deterministic, zero cross-thread synchronization. Great when I/O + handling fit on 1 core. |
| **`DedicatedThreadStrategy`** | 1 poller thread per `IInputChannel` (each calling `dispatchFrames` directly) + 1 `StepScheduler` thread (exits immediately if `step()` returns `RepeatNever`). | Multiple fast input channels where handler work is light and doesn't need a worker pool. |
| **`ThreadPoolStrategy`** | `C` poller threads (1 per input channel) push `IngressFrame`s into lock-free queues; `W` worker threads pop and run `dispatchFrames`. | CPU-heavy handlers (e.g., XML XSD validation) that would otherwise stall socket/SHM polling. |

### Why Have Queues Between Pollers and Workers?
If a handler takes 500 µs to validate an XML payload and the poller thread runs that validation itself, **nobody is reading the socket/SHM ring during those 500 µs**, causing kernel UDP buffer drops or SHM backpressure. Putting a bounded lock-free queue between pollers and workers lets pollers drain the kernel immediately while workers process in parallel.

To prevent unbounded memory growth if workers fall behind, `ThreadPoolStrategy` wires each queue to a `Common::Net::FlowController` (`common/include/common/net/FlowController.hpp`).

### Why `FlowController` Uses Hysteresis (80% Pause / 50% Resume)
If you paused ingress at `depth >= 80%` and resumed immediately at `depth < 80%`, a busy queue hovering around 80% would oscillate (`pause -> resume -> pause -> resume`) on every batch. Using two thresholds—pause at **80%** high watermark, resume only after draining to **50%** low watermark—creates a hysteresis band that gives workers breathing room and prevents thrashing.

### Adaptive Spinning vs. Kernel Blocking (`ShmInputChannel` & `runWorkerLoop`)
Pure busy-spinning (`while (true) {}`) burns 100% CPU when idle, whereas immediately sleeping or blocking in the kernel (`futex` / `pthread_cond_wait`) adds microsecond wake-up latency on every burst. Proxy bridges both:

- **`ShmInputChannel`** (`backend/shm/src/ShmInputChannel.cpp`): Spins with `Common::Compat::SpinBackoff` (`cpuPause()` for **64 iterations**) to catch immediate bursts with zero syscalls, then falls back to `ShmRingBuffer::waitForReadable()` (`ShmSignaler::waitUntil()`). On the producer/consumer side, `ShmRingBuffer` only triggers `ShmSignaler::notifyOneIfWaiting()` when `waiters > 0`.
- **`runWorkerLoop`** (`core/src/threading/ThreadPoolStrategy.cpp`): Drains up to **64 frames** into a persistent per-worker `std::array<Backend::IngressFrame, 64>` via `BlockingConcurrentQueue::try_dequeue_bulk()`, and falls back to `wait_dequeue_bulk_timed(..., 1 ms)` (backed by moodycamel's spin-before-sleep lightweight semaphore) when idle.

### Two Queue Topologies in `ThreadPoolStrategy`

`ThreadPoolStrategy` (`core/src/threading/ThreadPoolStrategy.cpp`) unifies both modes on pre-allocated `Common::Queue::BlockingConcurrentQueue<Backend::IngressFrame>` (vendored `moodycamel/concurrentqueue` with `QueueTraits::BLOCK_SIZE = 64`):

```mermaid
flowchart TB
    subgraph Unconstrained ["strictFifo = false (Shared BlockingConcurrentQueue, 4096)"]
        P1["Poller 0 (ProducerToken 0)"] --> MQ["BlockingConcurrentQueue (4096)"]
        P2["Poller 1 (ProducerToken 1)"] --> MQ
        MQ --> W1["Worker 0 (ConsumerToken)"]
        MQ --> W2["Worker 1 (ConsumerToken)"]
    end
    subgraph Strict ["strictFifo = true (Per-Worker BlockingConcurrentQueue, 1024)"]
        PA["Poller 0 (ProducerToken[0..W-1])"] -->|"Hash(flow) % W"| Q0["Worker 0 Queue (1024)"]
        PA -->|"Hash(flow) % W"| Q1["Worker 1 Queue (1024)"]
        Q0 --> WA["Worker 0 (ConsumerToken)"]
        Q1 --> WB["Worker 1 (ConsumerToken)"]
    end
```

1. **Unconstrained (`strictFifo = false`)**:
   - All pollers push into one shared pre-allocated `Common::Queue::BlockingConcurrentQueue<IngressFrame>` (`SharedQueueCapacity = 4096`) using per-channel explicit `ProducerToken`s and `try_enqueue_bulk`.
   - Any idle worker pops up to 64 frames into its persistent `std::array<IngressFrame, 64>` using its own `ConsumerToken` and processes them.
   - **Trade-off**: Best load balancing, but two packets from the same client/flow can be processed out of order by different workers.

2. **Strict FIFO (`strictFifo = true`)**:
   - Each worker owns a dedicated pre-allocated `Common::Queue::BlockingConcurrentQueue<IngressFrame>` (`WorkerQueueCapacity = 1024`).
   - `computeFlowWorkerIndex()` hashes `(channelIdx, protocol, metadata)` using FNV-1a so every packet from the same logical flow always lands on the **same worker** in exact arrival order.
   - **Why `findContiguousFlowRun()`?** If 10 consecutive packets in a batch hash to Worker 2, pushing them one by one updates the queue 10 times. `pollStrictFifo()` finds the contiguous run of packets going to the same worker and pushes the entire run in one `try_enqueue_bulk` call using that channel's explicit `ProducerToken` for that worker queue.
   - **Unified persistent-array worker draining (`runWorkerLoop`)**: Each worker drains up to 64 frames into its persistent `std::array<IngressFrame, 64>` (zero per-drain construction/destruction), groups consecutive frames with the same `channelIndex()` via `drainWorkerFrames()`, and resets only `[0..popped)` after dispatch.

---

## 5. Quick Cheat Sheet: Where to Look in the Code

- `IngressFrame`, `PooledFrameBacking`, `LeasedFrameBacking`: `backend/interface/include/backend/message/IngressFrame.hpp`
- `StagedPoolWindow`: `backend/interface/include/backend/memory/StagedPoolWindow.hpp`
- `BufferPool`: `common/include/common/memory/BufferPool.hpp`
- `Lease`: `backend/interface/include/backend/memory/Lease.hpp`
- `Detail::dispatchFrames` & `pollChannelBatch`: `core/src/threading/MessageDispatcher.cpp`
- `IHandler::processFrames` & `forwardSelectedBatchTo`: `core/src/handler/IHandler.cpp`
- `ThreadPoolStrategy`: `core/src/threading/ThreadPoolStrategy.cpp`
- `ConcurrentQueue` / `BlockingConcurrentQueue`: `common/include/common/queue/ConcurrentQueue.hpp` (vendored `common/third_party/moodycamel/`)
- `SmallSpanBuffer` & `FlowController`: `common/include/common/memory/SmallSpanBuffer.hpp`, `common/include/common/net/FlowController.hpp`
- `IOutputChannel` auto-framing & `ShmInputChannel` adaptive wait: `backend/interface/src/channel/IOutputChannel.cpp`, `backend/shm/src/ShmInputChannel.cpp`
