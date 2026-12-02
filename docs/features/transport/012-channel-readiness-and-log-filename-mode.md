# 012 — Channel-Level Startup Readiness, `LogFilenameMode`, and Optional Cargo

## 1. Overview & Problem Statement

1. **UDS Startup Race**: When launching multi-process UDS chains (via `proxyctl`, manually in separate terminals, or in containers), upstream handlers could start emitting before downstream handlers finished binding their `.sock` files—causing `ENOENT` / `0/64` dropped batches at startup.
2. **Duplicate Log Prefix & Redundant `component`**: `PROXY_LOG_*` previously populated both `record.component` (derived from `__FILE__` stem via `ComponentTag.hpp`) and `record.file` (`__FILE__`), producing duplicate prefixes like `[main] [main.cpp:19]`.
3. **Hard Cargo Requirement in CMake**: `cmake/ProxyCargo.cmake` used `find_program(CARGO_EXECUTABLE cargo REQUIRED)`, failing CMake configuration in C++-only environments without Rust installed.

---

## 2. Architecture & How It Works

### Channel-Level Startup Readiness (`isReady()` / `waitUntilReady()`)

```mermaid
sequenceDiagram
    participant Runner as HandlerRunner
    participant In as IInputChannel(s)
    participant Out as IOutputChannel(s)
    Runner->>In: 1. Bind all inputs (onConfigure)
    Runner->>Out: 2. Poll isReady() with shared deadline (channel.ready_timeout_ms)
    Note over Out: UDS probes ::connect() on .sock;<br/>SHM/File/UDP/InProc return true immediately
    Out-->>Runner: All ready (or timeout / SIGINT)
    Runner->>Runner: 3. Start event loop
```

- **Deadlock-free ordering**: Every handler binds all `IInputChannel`s during `onConfigure()` *before* `HandlerRunner` waits on `IOutputChannel`s, so even cyclic or fan-out/fan-in topologies converge in parallel.
- **Shared deadline**: Multiple output channels share a single deadline (`channel.ready_timeout_ms`, default `2000 ms`; `0` disables waiting), skipping `rejectChannel()` so an unbound DLQ never stalls startup.
- **C++ & Rust parity**: Implemented on `Backend::IOutputChannel` + `UdsOutputChannel` + `Core::Handler::HandlerRunner` (interruptible via `SIGINT`/stop) and `proxy_core::channel::OutputChannel` + `proxy_uds::UdsOutputChannel` + `proxy_core::runner::HandlerRunner`.

### `LogFilenameMode` & Removal of `component`
- Removed `log/include/log/ComponentTag.hpp` and `StructuredLogRecord::component` completely.
- Replaced `LogFormatOptions::includeFilename` with `LogFilenameMode` (`None`, `Stem`, `Full`), keeping `includeLine` orthogonal:
  - `log.filename = "full"` + `log.line = true` → `[UdsInputChannel.cpp:85]`
  - `log.filename = "stem"` + `log.line = true` → `[UdsInputChannel:85]`
  - `log.filename = "stem"` + `log.line = false` → `[UdsInputChannel]`
  - `log.filename = "none"` + `log.line = false` → no location bracket

### Optional Cargo in `cmake/ProxyCargo.cmake`
- Changed `find_program(CARGO_EXECUTABLE cargo REQUIRED)` to `find_program(CARGO_EXECUTABLE cargo)`, returning early from `proxy_add_rust_handler()` when Cargo is absent.

---

## 3. Design Decisions

- **Channel-level readiness over `proxyctl`-only orchestration**: Works identically for `proxyctl`, manual terminal launches in any order, and containerized deployments (shared Docker volume / Kubernetes `emptyDir`) without extra flag files or `proxyctl` complexity.
- **Kernel `connect()` probe for UDS**: Avoids stale ready-flag files on `SIGKILL` because the kernel immediately returns `ECONNREFUSED` when a listener dies and `0` when a live listener is bound.

---

## 4. Concrete Examples

```json
{
  "channel": {
    "ready_timeout_ms": 2000
  },
  "log": {
    "level": "info",
    "filename": "stem",
    "line": true
  }
}
```

---

## 5. Checklist

- [x] Add `isReady()` / `waitUntilReady()` to C++ `IOutputChannel` and Rust `OutputChannel`
- [x] Implement `UdsOutputChannel::isReady()` in C++ and Rust (with unit test)
- [x] Add shared-deadline `waitForOutputChannelsReady()` in C++ and Rust `HandlerRunner`
- [x] Remove `ComponentTag.hpp` / `component` and add `LogFilenameMode` (`None`, `Stem`, `Full`)
- [x] Make `cargo` optional in `cmake/ProxyCargo.cmake`
- [x] Update living architecture docs (`docs/architecture/transport-and-channel-abstractions.md`, `docs/architecture/logging-formatting-and-diagnostics.md`)
