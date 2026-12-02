# 019 — `StepAction` Scheduling, Rust SHM v6 Sync, and Cargo Build Integration

## 1. Overview & Problem Statement

Previously, `IHandler::step()` (C++) and `Handler::step()` (Rust) returned `void`, and execution strategies unconditionally slept **10 ms** between `step()` calls:

1. **Throttled Generators**: `DummySendHandler` with `"dummy.delay_ms" = 0` could only emit ~86 msg/s (~11.6 ms/msg with macOS timer slack), taking ~116 seconds to send 10,000 benchmark messages instead of <50 ms. It also ignored `"dummy.count"`.
2. **Wasted Threads & Wakeups**: Every handler that did *not* override `step()` (~12+ handlers) still ran a background thread waking up 100×/s to invoke an empty virtual function.
3. **Duplicated Timer Bookkeeping**: `DummySendHandler`, `FileIngressHandler`, and Rust `PerfSinkHandler` each maintained manual `last*Time` timestamps just to skip ticks between real intervals.
4. **Rust SHM & CMake Drift**: `crates/proxy-shm` still targeted SHM header v4 (`pthread_mutex_t`/`pthread_cond_t` on macOS, 384/640-byte headers) instead of C++ SHM v6 (unified 128-byte lock-free `ShmSyncBlock`, 512-byte `ShmHeader`, `FlagAbandoned`/`FlagFormatRaw`), and `cmake/ProxyCargo.cmake` skipped `cargo build` whenever an older binary already existed in `bin/`.

---

## 2. Architecture & How It Works

### `StepAction` & `StepScheduler`

`step()` now returns a `StepAction` directive (`core/include/core/handler/StepAction.hpp` in C++, `crates/proxy-core/src/handler.rs` in Rust):

- **`RepeatNow`**: Invoke `step()` again immediately without sleeping (used by `DummySendHandler` when `delay_ms == 0`).
- **`RepeatAfter(duration)`**: Fixed delay—wait `duration` *after* `step()` returns (used by `FileIngressHandler` and `GatherHandler`).
- **`RepeatEvery(duration)`**: Fixed rate—wait until `stepStart + duration` (used by `PerfSinkHandler` and `DummySendHandler` when `delay_ms > 0`).
- **`RepeatNever`**: Stop invoking `step()` while keeping the handler alive for input channels (the **default** for `IHandler::step()` and `Handler::step()`, and returned by `DummySendHandler` once `dummy.count` is reached).

```mermaid
flowchart LR
    Step["handler.step()"] --> Action{"StepAction"}
    Action -->|"RepeatNow"| Immediate["Next tick immediately"]
    Action -->|"RepeatAfter(d)"| WaitAfter["Interruptible wait(stepEnd + d)"]
    Action -->|"RepeatEvery(d)"| WaitEvery["Interruptible wait(stepStart + d)"]
    Action -->|"RepeatNever"| Exit["Exit step loop (0 idle wakeups)"]
    Immediate --> Step
    WaitAfter --> Step
    WaitEvery --> Step
```

- **Dedicated & ThreadPool strategies**: `StepScheduler::runLoop()` (`core/src/threading/StepScheduler.cpp`) runs on the dedicated step thread using a `condition_variable` + `Common::Compat::stop_callback` so long intervals wake up immediately on `stop()` / `SIGINT`. When `RepeatNever` is returned, the step thread exits right away.
- **Sequential strategy**: Remains strictly single-threaded (preserving its lock-free guarantee where callbacks and `step()` never overlap). It tracks `nextStepDeadline` and clamps each channel's poll timeout to `min(channelTimeout, timeUntil(nextStepDeadline))`.

### Rust SHM v6 & Cargo CMake Integration
- `crates/proxy-shm/src/sync.rs` and `crates/proxy-shm/src/ring_buffer.rs` now match C++ `ShmHeader` v6 (512 bytes across Linux and macOS), unified 128-byte lock-free `ShmSyncBlock` (`sequence` + `waiters`), `ShmSignaler::wait_until` / `notify_one_if_waiting`, `compute_slab_capacity`, `SLOT_FLAG_ABANDONED`, and `SLOT_FLAG_FORMAT_RAW`.
- `cmake/ProxyCargo.cmake` uses `add_custom_target(... ALL ... BYPRODUCTS ...)` so CMake always invokes Cargo (which handles incremental Rust fingerprinting itself) and `copy_if_different` updates `bin/`.
- `crates/handlers/perf-sink-handler/src/lib.rs` formats sizes, bandwidth, latencies, and `'`-grouped large numbers in human-readable units.

---

## 3. Design Decisions

- **No `Stop` variant in `StepAction`**: Keeping handler shutdown separate from `step()` scheduling preserves clean lifecycle supervision via `HandlerRunner` / signals. `RepeatNever` stops `step()` without tearing down the process.
- **Keep `step()` inline in `SequentialStrategy`**: Spawning a separate thread for `step()` in `SequentialStrategy` would break its single-threaded contract and introduce data races for handlers that rely on it.
- **Bounded retry backoff in `DummySendHandler`**: When `outputChannel().send()` fails (e.g., downstream UDS socket not yet bound), `DummySendHandler` does not increment `m_sentCount` and returns `RepeatAfter(10ms)` instead of burning through `dummy.count` with `ENOENT` errors.

---

## 4. Concrete Examples

```cpp
Core::Handler::StepAction DummySendHandler::step()
{
    if (m_maxCount > 0 && m_sentCount >= m_maxCount) {
        return Core::Handler::RepeatNever { };
    }
    if (!outputChannel().send(Backend::MessageView(Common::Memory::ByteView(m_messageText)))) {
        return Core::Handler::RepeatAfter(std::chrono::milliseconds(10));
    }
    ++m_sentCount;
    if (m_maxCount > 0 && m_sentCount >= m_maxCount) {
        return Core::Handler::RepeatNever { };
    }
    return m_delay.count() <= 0
        ? Core::Handler::StepAction(Core::Handler::RepeatNow { })
        : Core::Handler::StepAction(Core::Handler::RepeatEvery(m_delay));
}
```

---

## 5. Checklist

- [x] Add `StepAction` and `StepScheduler` in `core/` (C++) and `crates/proxy-core/` (Rust)
- [x] Update `SequentialStrategy`, `DedicatedThreadStrategy`, and `ThreadPoolStrategy` in C++ and Rust
- [x] Update `DummySendHandler` (`dummy.count` + `RepeatNow`/`RepeatEvery`/`RepeatNever`), `FileIngressHandler`, `GatherHandler`, and `PerfSinkHandler`
- [x] Update `crates/proxy-shm` to match C++ SHM v6 headers and fix `cmake/ProxyCargo.cmake` rebuilds
- [x] Add human-readable size/latency/bandwidth and `'`-grouped numbers to `perf-sink-handler`
- [x] Update living architecture docs (`docs/architecture/concurrency-and-lifecycle-supervision.md`, `docs/architecture/hot-path-memory-batching-and-dispatch-primer.md`)
