# 013 — Rate-Limited Log Macros & Configurable Source-Location Logging

## 1. Overview & Problem Statement

Two observability gaps existed across the `Proxy::Log` subsystem (`log/`) and transport backends (`backend/*`):

1. **Ad-hoc counter boilerplate for throttled logs**: Call sites across `file`, `socket`, `uds`, `shm`, and `vendor` maintained manual `std::atomic<std::uint64_t>` counters solely to pass into `Common::Diagnostics::shouldLogEventCount()`. Count-based sampling (`count <= 8 || count % 1024 == 0`) also behaves poorly at extremes—staying silent for hours on slow trickles while emitting thousands of lines/sec under 10M msg/s bursts.
2. **Missing source-location metadata & noisy logger names**: Operators and developers could not toggle filename, line, function, or column metadata from configuration across all handlers, while `spdlog`'s default pattern always emitted `[console]` / `[file]` / `[socket]` logger names.

This change introduces time-based `PROXY_LOG_*_EVERY(interval, ...)` macros, removes redundant backend throttle counters, disables `spdlog` logger names by default, and wires global `log.*` formatting options through `HandlerRunner::configureLogging()` onto `ILogSink`.

---

## 2. Architecture & How It Works

```mermaid
flowchart LR
    Config["Chain / Handler Config<br/>(log.level, log.filename, log.line,<br/>log.function, log.column)"] --> HR["HandlerRunner::configureLogging()"]
    HR -->|"Proxy::Log::setLevel()<br/>Proxy::Log::setFormatOptions()"| Sink["Active ILogSink<br/>(Console / File / Socket / Json)"]
    Macro["PROXY_LOG_* / PROXY_LOG_*_EVERY"] -->|"1. shouldLog(level)<br/>2. shouldLogEvery(s_lastLogNs, interval)<br/>3. capture __FILE__, __func__, __LINE__, __builtin_COLUMN()"| Record["StructuredLogRecord<br/>(pure event data)"]
    Record -->|"zero-copy pass-through"| Sink
```

### Key Components
- **Rate-Limited Macros (`log/include/log/LogMacros.hpp`)**:
  - `PROXY_LOG_TRACE_EVERY`, `PROXY_LOG_DEBUG_EVERY`, `PROXY_LOG_INFO_EVERY`, `PROXY_LOG_WARN_EVERY`, `PROXY_LOG_ERROR_EVERY`, and `PROXY_LOG_CRITICAL_EVERY` accept any `std::chrono::duration` (e.g. `std::chrono::seconds(5)`).
  - `shouldLog(level)` is checked first so disabled levels never evaluate arguments, call `steady_clock::now()`, or touch the `static std::atomic<std::int64_t> s_lastLogNs` CAS loop.
- **Sink-Owned Format Options (`log/include/log/ILogSink.hpp`, `log/src/SpdlogUtils.hpp`, `log/src/JsonLogSink.cpp`)**:
  - `LogFormatOptions` lives on `ILogSink` (`setFormatOptions()` / `getFormatOptions()`), keeping `StructuredLogRecord` as pure event data and avoiding per-log struct copies in `logStructured()`.
  - `Detail::applyDefaultSpdlogPattern()` configures `[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] %v` (omitting `%n` logger names) across `ConsoleLogSink`, `FileLogSink`, and `SocketLogSink`.
- **Central Handler Configuration (`core/src/handler/HandlerRunner.cpp`, `tools/proxy_runner/schema_validator.py`)**:
  - `HandlerRunner::configureLogging()` reads `log.level`, `log.filename` (default `true`), `log.line` (default `true`), `log.function` (default `false`), and `log.column` (default `false`) once for every handler.

---

## 3. Design Decisions

- **Time-based `std::chrono::duration` over raw integers or `PROXY_LOG_*_IF`**:
  - `std::chrono::duration` is unit-safe, supports sub-second intervals (`std::chrono::milliseconds(50)`), and matches `IInputChannel::Timeout`.
  - `PROXY_LOG_*_IF` was omitted because plain `if (pred) { PROXY_LOG_*(...); }` is clearer and avoids macro comma/control-flow pitfalls.
- **Keep `shouldLog(level)` in the macros**:
  - Even though `logStructured()` checks `shouldLog()`, the macro guard prevents formatting, JSON field serialization, argument evaluation, and clock/atomic reads when the level is disabled.
- **Formatting options on `ILogSink` rather than `StructuredLogRecord`**:
  - Sinks are configured up front via `setFormatOptions()`, so `Proxy::Log::logStructured()` forwards `const StructuredLogRecord&` directly with zero copies.

---

## 4. Concrete Examples

### Chain TOML Configuration
```toml
[config]
"log.level" = "info"
"log.filename" = true
"log.line" = true
"log.function" = false
"log.column" = false
```

### Rate-Limited Logging in C++
```cpp
if (sent < 0) {
    PROXY_LOG_ERROR_EVERY(std::chrono::seconds(5),
        "Failed to send to {destinationHost}:{destinationPort}: {errorMessage}",
        m_destHost, m_destPort, std::strerror(errno), message.size());
    return false;
}
```

---

## 5. Checklist
- [x] Add `PROXY_LOG_*_EVERY(interval, ...)` and source-location capture to `log/include/log/LogMacros.hpp`.
- [x] Migrate `backend/file`, `backend/socket`, `backend/uds`, `backend/shm`, and `backend/vendor` to `PROXY_LOG_*_EVERY` and remove redundant atomic counters.
- [x] Move `LogFormatOptions` onto `ILogSink` (`log/include/log/ILogSink.hpp`) and disable `spdlog` logger names by default (`log/src/SpdlogUtils.hpp`).
- [x] Wire `HandlerRunner::configureLogging()` (`core/src/handler/HandlerRunner.cpp`) and register `log.*` keys in `tools/proxy_runner/schema_validator.py`.
- [x] Add unit tests in `test/TestRateLimitedLogging.cpp` and `test/TestLog.cpp`.
- [x] Update `docs/architecture/logging-formatting-and-diagnostics.md` and add `docs/features/common/013-rate-limited-log-macros-and-configurable-source-location.md`.
