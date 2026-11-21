# 024: C++ Core Concurrency, SHM Initialization, and Transport Polling Hardening

## 1. Overview & Problem Statement

Following a comprehensive architectural and concurrency review of the C++ messaging engine (`REVIEW.md`), several critical correctness, concurrency, and hot-path inefficiencies were identified across `common`, `backend/interface`, `backend/shm`, and `core`:

1. **Data Race (Undefined Behavior) in `Common::Memory::BufferPool`**:
   - `BufferPool` implemented a lock-free 64-bit tagged Treiber stack (`m_head`), but stored free-list links in a non-atomic `std::vector<std::uint32_t> m_nextFree`.
   - When Thread A called `acquire()` and loaded `head` (pointing to `idx`), Thread B could concurrently pop `idx` and Thread C could `release(idx)`—writing `m_nextFree[idx] = unpackIndex(head)` while Thread A concurrently read `m_nextFree[idx]`. Under the C++ memory model, concurrent non-atomic read/write access to `m_nextFree[idx]` is Undefined Behavior even when protected by a subsequent tagged CAS on `m_head`.
2. **Cross-Process File-Lock Initialization Race in `ShmRingBuffer::mapMemory`**:
   - `ShmRingBuffer::mapMemory` checked `open(..., O_CREAT | O_EXCL)` to determine `isNewlyCreated` *before* acquiring the advisory lock `flock(m_fd, LOCK_EX)`.
   - If Process B opened the newly created file (`EEXIST` -> `isNewlyCreated = false`) and acquired `flock(m_fd, LOCK_EX)` before Process A could acquire `flock` and call `ftruncate()`, Process B observed `st.st_size == 0 != totalBytes` and permanently failed initialization.
   - Additionally, `isNewlyCreated` wrote `m_header->magic = ShmHeader::Magic` with relaxed ordering *before* initializing the slot sequences and `ShmSignaler` sync blocks.
3. **No-Op Base Implementation of `IInputChannel::pauseIngress()` / `resumeIngress()`**:
   - While `ChannelRegistry` and `ThreadPoolStrategy` invoked `pauseIngress()` and `resumeIngress()` upon reaching high/low watermarks, `Backend::IInputChannel` defaulted to empty no-ops and `isIngressPaused()` hardcoded `return false`. Concrete transports (`UdsInputChannel`, `SocketInputChannel`, `ShmInputChannel`, `InProcInputChannel`, `FileInputChannel`) never paused polling when backpressure was asserted.
4. **Degenerate `KqueueSocketPoller::receiveBatch` Implementation**:
   - `KqueueSocketPoller::receiveBatch()` delegated to `ISocketPoller::receiveBatch()`, which called `KqueueSocketPoller::receive()` in a loop—re-running single-slot setup on every datagram instead of draining the socket with `recvmsg(..., MSG_DONTWAIT)` and waiting on `kevent()` only when the socket buffer was empty.
5. **Double `MessageView::from()` Envelope Parsing & String Assignment in `ThreadPoolStrategy`**:
   - In `strictFifo` mode, `ThreadPoolStrategy` parsed and validated the 18-byte `EnvelopeHeader` via `MessageView::from()` in the poller thread to compute the FNV-1a flow worker hash, discarded the parsed view, and re-parsed `MessageView::from()` a second time on the worker thread inside `dispatchReceivedBatch()`.
   - Furthermore, `MessageTask::assign()` and `assignSlice()` unconditionally overwrote `std::string m_channelName` even when reusing an SPSC ring slot for the same channel, and `ThreadPoolStrategy` worker threads exited immediately on `stop_requested()` without draining remaining in-flight tasks in `m_workerQueues` or `m_sharedQueue`.

---

## 2. Architecture & How It Works

```mermaid
flowchart LR
    subgraph Poller ["Channel Poller Thread"]
        CHK{"channel.isIngressPaused()?"}
        RECV["receiveBatch(slots)<br/>(Direct Kqueue / Posix Batch Drain)"]
        HASH["computeFlowWorkerIndex()<br/>(Parses MessageView Once)"]
        TASK["populateTaskFromSlot()<br/>(Caches Pre-Parsed Header & Reuses channelName)"]
        CHK -->|No| RECV --> HASH --> TASK
        CHK -->|Yes| YIELD["1ms Cooperative Backpressure Wait"]
    end

    subgraph Pool ["Common::Memory::BufferPool"]
        HEAD["atomic<uint64_t> m_head (32b Tag : 32b Index)"]
        NEXT["vector<atomic<uint32_t>> m_nextFree (Relaxed Atomic Links)"]
        HEAD --> NEXT
    end

    subgraph Worker ["Worker Thread"]
        DRAIN["drainContiguous() + Shutdown Drain"]
        DISP["dispatchReceivedBatch()<br/>(Uses Pre-Parsed MessageView Zero-Reparse)"]
        DRAIN --> DISP
    end

    TASK --> DRAIN
    RECV -.->|Acquires BufferSlice| Pool
```

---

## 3. Design Decisions

1. **Atomic Free-List Links (`std::vector<std::atomic<std::uint32_t>>`) in `BufferPool`**:
   - Every element in `m_nextFree` is now `std::atomic<std::uint32_t>` loaded and stored with `std::memory_order_relaxed`, paired with `std::memory_order_acq_rel` / `std::memory_order_release` on `m_head`. This eliminates the C++ memory-model data race while compiling to identical machine instructions on x86_64 and ARM64.
2. **Lock-First SHM Initialization Protocol**:
   - `ShmRingBuffer::mapMemory` opens the backing file with `O_RDWR | O_CREAT` and immediately acquires `flock(m_fd, LOCK_EX)` *before* inspecting `fstat()`.
   - Whoever holds the exclusive lock when `st.st_size == 0` performs `ftruncate()`, initializes all slots and `ShmSignaler` blocks, executes an `atomic_thread_fence(memory_order_release)`, and publishes `m_header->magic = ShmHeader::Magic` last. Any concurrent opener waiting on `flock()` is guaranteed to observe the fully sized and initialized mapping.
3. **Atomic Pause State in `Backend::IInputChannel`**:
   - `IInputChannel` now maintains `std::atomic<bool> m_ingressPaused { false }`, and all execution strategies (`SimpleExecutionStrategy`, `SequentialStrategy`, `DedicatedThreadStrategy`, `ThreadPoolStrategy`) check `channel.isIngressPaused()` before polling, automatically extending backpressure support to every concrete transport implementation.
4. **Pre-Parsed Envelope Caching in `MessageTask`**:
   - When `computeFlowWorkerIndex()` parses a valid `MessageView` at ingress, `MessageTask::setParsedEnvelope()` caches the validated header fields (`version`, `protocol`, `metadataLength`, `payloadLength`, `timestampNs`). On the worker thread, `task.parsedView()` reconstructs the `MessageView` in $O(1)$ without re-validating magic, version, or big-endian lengths.

---

## 4. Concrete Examples

### Atomic Treiber Stack in `BufferPool`
```cpp
std::uint64_t head = m_head.load(std::memory_order_acquire);
while (true) {
    const std::uint32_t idx = unpackIndex(head);
    if (idx == InvalidIndex) {
        return std::nullopt;
    }
    const std::uint32_t next = m_nextFree[idx].load(std::memory_order_relaxed);
    const std::uint64_t desired = packHead(unpackTag(head) + 1U, next);
    if (m_head.compare_exchange_weak(head, desired, std::memory_order_acq_rel, std::memory_order_acquire)) {
        ...
    }
}
```

### Pre-Parsed `MessageView` Propagation in `ThreadPoolStrategy`
```cpp
std::optional<::Backend::MessageView> preParsed;
const std::size_t workerIdx = computeFlowWorkerIndex(
    ctx.channelIdx, firstSpan, batchSlots[runStart].format(), numWorkers, &preParsed);
...
populateTaskFromSlot(slot, ctx.channelName, batchSlots[pktIdx], ctx.scratch.slice(pktIdx), preParsed);
```

---

## 5. Tasks / Checklist

- [x] Make `BufferPool::m_nextFree` atomic (`std::vector<std::atomic<std::uint32_t>>`) to eliminate Treiber stack data race.
- [x] Fix `ShmRingBuffer::mapMemory` to acquire `flock(LOCK_EX)` before checking `st_size == 0` and publish `magic` last after a release fence.
- [x] Implement default atomic `m_ingressPaused` state in `Backend::IInputChannel` and enforce pause checks across all execution strategies.
- [x] Implement native batch non-blocking `recvmsg(MSG_DONTWAIT)` draining + `kevent` waiting in `KqueueSocketPoller::receiveBatch` and `recvmmsg(MSG_DONTWAIT)` batch draining in `IoUringSocketPoller::receiveBatch`.
- [x] Cache pre-parsed `MessageView` fields in `MessageTask`, replace `std::string m_channelName` with fixed inline `std::array<char, 64>` storage, and drain in-flight tasks on worker shutdown in `ThreadPoolStrategy`.
- [x] Add lockless single-producer `pushBatchSingleProducer` / `tryPushBatchSingleProducer` fast path to `SpscQueue` for single-channel `ThreadPoolStrategy` pollers.
- [x] Implement zero-copy leased shared-memory reception (`ShmInputChannel::providesOwnMemory() == true`, `ShmRingBuffer::popSlot` + `SettlementToken` releasing slot sequences upon handler settlement).
- [x] Propagate egress `send()` / `sendBatch()` failures as `Backend::Dropped(503)` across forwarding handlers (`XmlVerificationHandler`, `OrderValidationHandler`, `MergeHandler`, `SplitHandler`, `RouteHandler`) so failed deliveries are never falsely Acked.
- [x] Add unit tests covering concurrent SHM initialization, zero-copy leased SHM settlement, base `IInputChannel` pause/resume, lockless single-producer `SpscQueue` + inline task channel names, and egress send failure handling.
- [x] Verify all C++ unit tests pass and format modified files with `clang-format`.
