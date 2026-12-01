# 010 — SHM Decomposition, Crash-Safe Signaling, and InProc Blocking Wait

## 1. Overview & Problem Statement

As `backend-shm` grew to support three storage tiers (inline ring slots, an out-of-band lock-free slab, and Tier-3 file staging for >64 KB payloads), several structural and correctness issues accumulated:

1. **Monolithic `ShmRingBuffer` (1,340 LOC)**: `backend/shm/src/ShmRingBuffer.cpp` combined POSIX file locking and `mmap` setup, Vyukov MPMC ring mechanics, Tier-3 file pooling (`StagedFilePool`), consumer `mmap` caching, and `EnvelopeHeader` wire encoding in one file.
2. **Dangling Lease Lifetime**: `ShmSlotLease` held raw `ShmRingBuffer*` and `ShmSlabAllocator*` pointers. Moving or destroying a `ShmRingBuffer` while `IngressFrame`s were still queued inside `ThreadPoolStrategy` could leave leases pointing at unmapped memory.
3. **Silent Format Loss**: `ShmRingBuffer::push(..., PayloadFormat::Raw)` ignored `format` on Tier-1 (inline) and Tier-2 (slab) slots, hardcoding `PayloadFormat::Enveloped` on pop.
4. **Tier-3 Staging Bugs**:
   - Failed passthrough sends in `ShmOutputChannel` unlinked pooled staged files (`FlagPooled`) instead of leaving them for reuse.
   - `StagedFilePool::growSlot()` ran placement-`new` on `StagedFileHeader` in shared memory while consumers could hold cached mappings.
5. **Fragile Cross-Process Signaling**: On macOS/POSIX, `ShmSignaler` placed a `PTHREAD_PROCESS_SHARED` `pthread_mutex_t`/`pthread_cond_t` inside `mmap` using `CLOCK_REALTIME`. A process crashing mid-wait permanently deadlocked peers, and `force` wakeups caused unnecessary syscalls even when `waiters == 0`.
6. **`InProcInputChannel` Busy-Spinning**: `InProcRing` used a non-blocking `ConcurrentQueue` and ignored `receiveBatch()`'s `timeout`, spinning at 100% CPU when idle.

---

## 2. Architecture & How It Works

`ShmRingBuffer` is decomposed into focused internal collaborators while keeping `ShmRingBuffer` transport-pure (opaque byte spans and scatter-gather segments):

```mermaid
flowchart LR
    Out["ShmOutputChannel<br/>(Envelope + Backpressure)"] --> Ring["ShmRingBuffer<br/>(Vyukov MPMC Ring)"]
    In["ShmInputChannel<br/>(SpinBackoff + Wait)"] --> Ring
    Out -. "Passthrough Ref" .-> Stage["ShmStagedStore<br/>(Tier-3 >64 KB Files)"]
    Ring --> State["std::shared_ptr&lt;ShmRingState&gt;<br/>(Lifetime Anchor)"]
    State --> Map["ShmMapping<br/>(RAII open/flock/mmap)"]
    State --> Slab["ShmSlabAllocator<br/>(Tier-2 64 KB Blocks)"]
    State --> Leases["ShmSlotLease[]<br/>(Retains shared_ptr&lt;ShmRingState&gt;)"]
    Ring --> Stage
    Ring --> Sig["ShmSignaler<br/>(atomic sequence + waiters)"]
```

### Key Mechanisms
- **Lifetime Anchoring (`ShmRingState`)**: `ShmRingBuffer` owns a `std::shared_ptr<ShmRingState>` (`backend/shm/src/ShmRingState.hpp`). Popping an inline or slab frame stores a copy of that `shared_ptr` inside the pre-allocated `ShmSlotLease` (zero heap allocations per frame). On `ShmSlotLease::settle()`, the `shared_ptr` is moved onto the stack before releasing the slot sequence so `ShmRingState` outlives settlement even if the `ShmRingBuffer` was moved or destroyed.
- **Lock-Free `ShmSyncBlock` (`ShmSignaler`)**: Uses two cache-line-isolated `std::atomic<uint32_t>` counters (`sequence` and `waiters`) with identical 128-byte layout on Linux and macOS (`ShmHeader::Version = 6`). Linux uses `SYS_futex` (`FUTEX_WAIT` / `FUTEX_WAKE`); macOS/POSIX uses a monotonic `Common::Compat::SpinBackoff` sleep loop. `notifyOneIfWaiting()` issues a `seq_cst` fence and only wakes when `waiters > 0`.
- **RAII Staging & Passthrough (`ShmStagedStore`)**: Encapsulates `StagedFilePool`, one-off `shm_stage_*` files, consumer `MAP_SHARED` caching, and `StagedPassthroughRef`—an RAII guard that checks `FlagPooled` before unlinking if a downstream ring push fails.
- **Shared Backoff (`Common::Compat::SpinBackoff`)**: `common/include/common/compat/CpuPause.hpp` centralizes `cpuPause()` (`_mm_pause` / `yield`) and three-stage `SpinBackoff` used by `ShmInputChannel`, `ShmOutputChannel`, `ShmSignaler`, and `ThreadPoolStrategy`.
- **`InProcRing` Blocking Wait**: `InProcRing` (`backend/inproc/src/InProcRing.hpp`) uses `Common::Queue::BlockingConcurrentQueue` so `InProcInputChannel::receiveBatch()` honors `timeout` via `wait_dequeue_bulk_timed()` instead of busy-spinning.

---

## 3. Design Decisions

| Decision | Rationale & Alternatives |
|---|---|
| **Keep custom Vyukov ring + `ShmSignaler` instead of pulling in Eclipse `iceoryx2` or `Boost.Interprocess`** | `iceoryx2` brings a Rust core and heavy build/Conan complexity; `Boost.Interprocess` `message_queue` copies payloads twice and hits the same Darwin `pthread_cond_t` limitations. Decomposing the existing ~200 LOC Vyukov ring fixes the fragility with zero new dependencies. |
| **Keep Tier-3 staged files inside `ShmStagedStore`** | Preserves backend swappability so occasional >64 KB payloads work transparently over SHM, while isolating the pooling/caching logic in `backend/shm/src/ShmStagedStore.cpp` if it is ever simplified later. |
| **Store `PayloadFormat::Raw` in `ShmSlot::flags` (`FlagFormatRaw`)** | Adds 1 bit to `ShmSlot::flags` with zero struct size change (`sizeof(ShmSlot) == 2048`), preserving `Raw` vs. `Enveloped` end-to-end across Tier 1 and Tier 2. |

---

## 4. Concrete Examples

### Using `Common::Compat::SpinBackoff` for Lock-Free Retry Loops
```cpp
#include "common/compat/CpuPause.hpp"

Common::Compat::SpinBackoff backoff(64, 16); // 64 cpuPause() spins, then 16 std::this_thread::yield()
while (!tryPush()) {
    if (!backoff.spinOnce()) {
        // Transition to kernel wait (e.g., ShmRingBuffer::waitForWritable)
        break;
    }
}
```

### Benchmarking SHM and InProc Throughput
```bash
./build/gcc16-release/bin/proxy_benchmark --messages 100000 --payload-size 4096
```

---

## 5. Checklist

- [x] Extract `ShmMapping` (`backend/shm/src/ShmMapping.hpp`, `backend/shm/src/ShmMapping.cpp`).
- [x] Extract `ShmStagedStore` & `StagedPassthroughRef` (`backend/shm/src/ShmStagedStore.hpp`, `backend/shm/src/ShmStagedStore.cpp`).
- [x] Anchor `ShmSlotLease` lifetime with `std::shared_ptr<ShmRingState>` (`backend/shm/src/ShmRingState.hpp`).
- [x] Preserve `PayloadFormat::Raw` via `ShmSlot::FlagFormatRaw` and move envelope framing to `ShmOutputChannel`.
- [x] Replace `PTHREAD_PROCESS_SHARED` condvar in `ShmSignaler` with lock-free `sequence` + `waiters` (`ShmHeader::Version = 6`).
- [x] Add `Common::Compat::cpuPause()` / `SpinBackoff` (`common/include/common/compat/CpuPause.hpp`).
- [x] Switch `InProcRing` to `BlockingConcurrentQueue` so `InProcInputChannel` honors `timeout`.
- [x] Add regression tests in `test/TestShmBackend.cpp` and `test/TestStageAndReference.cpp` and verify C++20 & C++17 builds.
