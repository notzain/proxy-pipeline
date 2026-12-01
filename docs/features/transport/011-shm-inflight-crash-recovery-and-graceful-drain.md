# 011 — SHM In-Flight Crash Recovery & Graceful Shutdown Drain

## 1. Overview & Problem Statement

High-throughput Shared Memory (`shm`) pipelines bypass the kernel on every message, which means a process crash (`SIGKILL`, `SIGSEGV`, or container restart) does not automatically tear down state the way a TCP or Unix Domain Socket does. Previously, three gaps caused dropped packets or permanent ring stalls:

1. **Consumer crash mid-flight**: `ShmRingBuffer::popBatch()` advances `readIndex` immediately, leaving `slot.sequence == pos + 1` until `ShmSlotLease::settle()` runs after downstream processing. If a consumer crashed while holding frames (e.g., in `ThreadPoolStrategy` worker queues), those messages were lost on restart and their ring slots/slab blocks were leaked. Additionally, `FlagStagedFile` released its ring slot immediately on pop rather than on settlement.
2. **Producer crash mid-write**: If a producer crashed after claiming a slot via `writeIndex` CAS and before storing `slot.sequence = pos + 1`, consumers saw `diff < 0` forever and stalled indefinitely at `readIndex`—even though newer committed messages sat intact right behind the stuck slot.
3. **Docker IPC namespace coupling & shutdown drain race**: `proxyctl docker generate` attached downstream SHM containers via `ipc: "service:<first>"`, wiping `/dev/shm` if the first container recreated; and `ThreadPoolStrategy::stop()` signaled pollers and workers simultaneously, risking a race where workers exited before a poller finished enqueueing its last batch.

This feature closes all three gaps with **zero hot-path overhead** by keeping normal `push()` / `pop()` execution unchanged and performing all liveness probing and recovery strictly on cold paths (attach, receive timeout, and shutdown).

---

## 2. Architecture & How It Works

### 2.1 OS-Level Peer Liveness (`ShmPeerLock`)

`backend/shm/src/ShmPeerLock.hpp` and `backend/shm/src/ShmPeerLock.cpp` manage sidecar advisory locks (`<shmPath>.prod.lock` and `<shmPath>.cons.lock`) using `flock`:

- On `ShmRingBuffer` construction with `ShmRingRole::Producer` or `ShmRingRole::Consumer`, the channel probes `flock(LOCK_EX | LOCK_NB)` first.
- If exclusive acquisition succeeds, **zero other live peers of that role exist** (the OS kernel automatically releases `flock` locks on process crash). Recovery runs safely under `LOCK_EX`, and the lock then downgrades to `LOCK_SH` so additional peers of the same role can attach concurrently.

```mermaid
sequenceDiagram
    autonumber
    participant P as Producer (ShmOutputChannel)
    participant Ring as ShmRingBuffer (/dev/shm)
    participant C1 as Consumer #1 (Crashes)
    participant C2 as Consumer #2 (Restarted)

    P->>Ring: push(msg0..msg2) -> seq = pos+1
    C1->>Ring: popBatch() -> readIndex += 3 (seq stays pos+1)
    Note over C1: Process crashes before settle()!
    Note over C1: OS kernel releases .cons.lock automatically
    C2->>Ring: ShmPeerLock::acquire(Consumer)
    Note over C2: LOCK_EX | LOCK_NB succeeds (sole live consumer)
    C2->>Ring: Scan [readIndex-capacity, readIndex) for seq == pos+1
    C2->>Ring: Queue unsettled positions for FIFO replay
    C2->>Ring: Downgrade .cons.lock to LOCK_SH
    C2->>Ring: popBatch() -> replays msg0..msg2, settles slots & slabs
```

### 2.2 Consumer Crash Replay & Deferred Tier-3 Settlement

- **Inline & Slab slots (`FlagInline`, `FlagIndirect`)**: Because `ShmSlot::sequence` remains `pos + 1` until `ShmSlotLease::settle()`, all unsettled payloads remain untouched in SHM. When a sole consumer attaches, it queues those positions in `ShmRingState::recoveryPositions` and `popBatch()` / `popFrame()` drains them first in FIFO order.
- **Staged file slots (`FlagStagedFile`)**: `ShmRingBuffer::populateFrameFromClaimedSlot()` now binds the `ShmSlotLease` into `ShmStagedFileLease::ringSlotLease` (`backend/shm/src/ShmStagedFileLease.hpp`) instead of releasing the ring slot on pop, making large Tier-3 staged payloads equally recoverable.

### 2.3 Producer Crash Skip (`FlagAbandoned`)

- **On producer restart**: When a sole producer attaches, any slot in `[readIndex, writeIndex)` still at `sequence == pos` (claimed, never committed) is marked `ShmSlot::FlagAbandoned` and committed (`sequence = pos + 1`), waking consumers to skip only that slot.
- **Without producer restart**: When `ShmInputChannel::receiveBatch()` hits a receive timeout, it calls `ShmRingBuffer::recoverAbandonedWriteSlot()`, which probes `<path>.prod.lock` and skips only the single stuck `readIndex` slot if no live producer exists—preserving all subsequent committed messages.

### 2.4 Ordered Shutdown Drain & Docker `tmpfs`

- `ThreadPoolStrategy::wait()` (`core/src/threading/ThreadPoolStrategy.cpp`) joins `m_channelThreads` (pollers) **before** calling `request_stop()` on `m_workerThreads`, guaranteeing every polled frame is drained before workers exit.
- `tools/proxyctl/commands/docker.py` mounts a shared Compose `tmpfs` volume (`proxy_shm:/dev/shm`) across all services in an `shm` chain instead of `ipc: "service:<first>"`, so queued rings survive individual container restarts.

---

## 3. Design Decisions

- **Sidecar `flock` files over per-message heartbeats or PIDs**: Recording `ownerPid` or timestamps on every `ShmSlot` adds atomic stores on the hot path. `flock` on `.prod.lock` / `.cons.lock` runs once at attach and on receive timeout, adding **0 ns** to `push()` / `pop()`.
- **Separate `.prod.lock` / `.cons.lock` over `fcntl` byte-range locks on the SHM fd**: POSIX `fcntl` record locks are dropped if *any* fd to the same inode is closed in the process; separate `flock` fds avoid accidental lock loss when multiple channels exist in one process.
- **Surgical replay/skip over full ring `reset()`**: Resetting `readIndex = writeIndex = 0` on crash would discard up to `capacity` healthy queued messages. Replaying `seq == pos + 1` slots and skipping only `seq == pos` slots minimizes packet loss to zero for consumer crashes and at most one uncommitted frame for producer crashes.

---

## 4. Concrete Examples

Attaching with explicit recovery roles (done automatically by `ShmInputChannel` and `ShmOutputChannel`):

```cpp
// Producer attaches with ShmRingRole::Producer (marks uncommitted writes FlagAbandoned if sole producer)
Proxy::Backend::Shm::ShmOutputChannel producer("out", "/dev/shm/orders.dat", 1024);

// Consumer attaches with ShmRingRole::Consumer (replays unsettled in-flight slots if sole consumer)
Proxy::Backend::Shm::ShmInputChannel consumer("in", "/dev/shm/orders.dat", 1024);
```

Generated Docker Compose volume configuration for `shm` chains (`tools/proxyctl/commands/docker.py`):

```yaml
volumes:
  proxy_shm:
    driver: local
    driver_opts:
      type: tmpfs
      device: tmpfs
```

---

## 5. Tasks / Checklist

- [x] Implement `ShmPeerLock` (`backend/shm/src/ShmPeerLock.hpp`, `backend/shm/src/ShmPeerLock.cpp`).
- [x] Add `ShmRingRole`, `FlagAbandoned`, unsettled slot replay, and `recoverAbandonedWriteSlot()` in `ShmRingBuffer` and `ShmInputChannel`.
- [x] Defer `FlagStagedFile` slot release to `ShmStagedFileLease::settle()`.
- [x] Order `ThreadPoolStrategy::wait()` to join pollers before stopping workers.
- [x] Switch `proxyctl docker generate` SHM chains to a shared `tmpfs` volume (`proxy_shm:/dev/shm`).
- [x] Add multi-process `fork()`/`_exit()` recovery tests in `test/TestShmBackend.cpp` and update `tools/proxyctl/tests/test_docker.py`.
