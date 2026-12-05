# FileBackend Log Mode, Payload File Materializer, and Common CRC32

## 1. Overview & Problem Statement

This feature introduces three complementary capabilities across `backend/file`, `core/`, `common/`, and `tools/`:

1. **`FileTransportMode::Log` (`"log"`, now the default `FileBackend` mode)**:
   - `file` mode creates one `.dat` file per message, bottlenecking at ~6k–7k msg/s due to per-message filesystem metadata (`open`/`rename`/`unlink`).
   - `batch` mode packs `sendBatch()` calls into `PXSG` `.seg` files, but falls back to one `.seg` per message when producers call single-message `send()` (`N = 1`).
   - `log` mode writes sequentially into append-only `PXLG` segments (`log_<id>.seg`), rolling at a configurable size threshold (`16 MiB` default), with per-consumer persistent cursors (`cursors/<consumer_id>.cur`) for crash recovery and multi-consumer segment reclamation.
2. **Handler-Side `Core::Io` Payload Materialization & Extensible `FileType`**:
   - External inspection tools (AV scanners, archive extractors, binary analyzers) often require a filesystem path rather than an in-memory `span<const std::byte>`, while `Backend::MessageView` intentionally hides transport backings.
   - `Core::Io::FileType` lets handlers sniff magic bytes in memory in nanoseconds (and define custom formats without modifying `core/`), while `Core::Io::PayloadFileMaterializer` stages only relevant payloads to `tmpfs` (`/dev/shm/proxy_payloads`) behind a move-only RAII `PayloadFile` handle.
3. **Cross-Platform `Common::Hash::crc32` & Wiretap Enhancements**:
   - Generic IEEE 802.3 CRC32 (`0xEDB88320`) in `common/` using ARM64 hardware instructions (`__crc32d`/`__crc32w`/`__crc32b`) when available and portable slicing-by-8 elsewhere.
   - `tools/proxy_runner/wiretap.py` and `tools/proxyctl/commands/inspect.py` now support non-destructive `PXLG` tailing, waiting for channels to appear on startup, `ShmHeader` v6 (`512`-byte header), and displaying backend transport header metadata.

---

## 2. Architecture & How It Works

```mermaid
flowchart LR
    P["Producer (FileOutputChannel)"] -->|"writev() + CRC32"| SEG["log_0000000000000001.seg (PXLG)"]
    SEG -->|"Batched pread() / mmap (>256 KiB)"| R["Consumer (FileLogReader)"]
    R -->|"Zero-copy IngressFrame"| H["Handler (onMessageReceived)"]
    H -->|"1. Sniff FileType in RAM"| FT["Core::Io::detectFileType()"]
    H -->|"2. Stage if needed"| MAT["PayloadFileMaterializer -> tmpfs"]
    H -->|"3. Ack / Reject"| R
    R -->|"Ping-pong pwrite() (batchSettler)"| CUR["cursors/<consumer_id>.cur (PXCR)"]
    R -->|"Unlink sealed seg < min(cursors)"| SEG
    SEG -.->|"Non-destructive tail (in-memory offset)"| WT["FileWiretap (proxyctl inspect)"]
```

### `PXLG` Log & `PXCR` Cursor Wire Formats
- **`FileLogHeader` (`12` bytes, little-endian)**: `"PXLG"` magic (`4B`), `version` (`1`, `4B`), `reserved` (`4B`).
- **`LogRecordHeader` (`8` bytes, little-endian)**: `length` (`4B`), `crc32` (`4B`, computed over the full framed message bytes). When a segment reaches `maxSegmentBytes`, `FileLogWriter` appends a seal sentinel (`length = 0xFFFFFFFF`) and opens `segmentId + 1`.
- **`LogCursorHeader` (`36` bytes, little-endian)**: `"PXCR"` magic (`4B`), `version` (`1`, `4B`), `generation` (`8B`), `segmentId` (`8B`), `byteOffset` (`8B`), `crc32` (`4B`). Stored as two alternating slots (`offset 0` and `offset 36`) updated via a single `pwrite()`, avoiding temp-file creation/rename overhead while remaining torn-write safe.

### Oversized Record Handling
When a single record exceeds `256 KiB` (`kMaxBatchReadBytes`), `FileLogReader` maps only the page-aligned payload range read-only via `::mmap()` (`file:log-mmap`) instead of allocating a large heap vector, keeping memory usage demand-paged while leaving `MessageView::payload()` unchanged for all handlers.

---

## 3. Design Decisions

- **Append-only segments + per-consumer cursors over in-segment refcounts**: Putting mutable refcounts inside segment files causes consumer-to-consumer write races, leaks segments if a consumer crashes, and cannot tell a rebooted consumer where it left off. Keeping segments append-only and giving each consumer its own `.cur` file eliminates cross-consumer contention and enables $O(1)$ crash recovery.
- **Batched `pread()` over live `mmap` for active segments**: Active `log_*.seg` files grow continuously. A single batched `pread()` per `readBatch()` cuts syscalls from ~192 to 2 per 64-message batch without `mmap` remapping or `SIGBUS` hazards, while immutable oversized records (`> 256 KiB`) use `mmap`.
- **`tmpfs` materializer over FUSE**: Staging payloads to `/dev/shm/proxy_payloads` via `PayloadFileMaterializer` avoids FUSE per-syscall context-switch overhead, kernel privilege requirements, and crash-hang risks, while keeping `MessageView` pure and backend-agnostic.
- **Open `constexpr` `FileType` descriptors**: Bundling `{ name, extension, match }` in a trivially copyable struct (matching `Core::Handler::HandlerProtocol`) lets handlers add custom format matchers locally without editing `core/`.
- **Unified default channel path (`/tmp/proxy_file_<name>`)**: Aligned `FileBackend` with `ShmBackend` (`/tmp/proxy_shm_<name>.dat`), `UdsBackend` (`/tmp/proxy_uds_<name>.sock`), and `proxyctl inspect` so chains can omit explicit `path` overrides and switch backends cleanly.

---

## 4. Concrete Examples

### Configuring `FileBackend` in `log` mode (TOML)
```toml
backend = "file"

[config]
"file.mode" = "log"
"file.segment_size_bytes" = 16777216
"file.consumer_id" = "inspector_worker"
```

### Handler-Side Sniffing & `tmpfs` Materialization (C++)
```cpp
#include "core/io/FileType.hpp"
#include "core/io/PayloadFileMaterializer.hpp"

inline constexpr Core::Io::FileType CustomArchive {
    "custom_archive", ".carc", &Core::Io::matchMagic<0, 'C', 'A', 'R', 'C'>
};

Backend::MessageResult InspectorHandler::onMessageReceived(
    std::string_view, const Backend::MessageView& message)
{
    constexpr std::array kTargets { CustomArchive, Core::Io::FileTypes::Zip, Core::Io::FileTypes::Png };
    const Core::Io::FileType ft = Core::Io::detectFileType(message, kTargets);
    if (ft.isUnknown()) {
        return forwardTo(outputChannel(), message);
    }

    auto staged = m_materializer.materialize(message, { .extensionHint = ft.extension });
    if (!staged.isOk()) {
        return Backend::Dropped { .reason = staged.unwrapErr().message, .errorCode = 500 };
    }

    auto file = std::move(staged).unwrap();
    if (!m_scanner.scanPath(file.path())) {
        return Backend::Dropped { .reason = "Inspection failed", .errorCode = 403 };
    }
    return forwardTo(outputChannel(), message);
}
```

### Wiretapping from Chain Startup
```bash
# Terminal 1: start inspect before the chain; it waits for the channel and prints transport headers
./proxyctl inspect -c chains/benchmark_perf_cpp.toml perf_stream

# Terminal 2: launch the chain
./proxyctl run chains/benchmark_perf_cpp.toml --preset gcc16-release
```

---

## 5. Tasks / Checklist

- [x] Add `FileTransportMode::Log`, `FileLogOptions`, `FileLogFormat`, `FileLogWriter`, `FileLogCursorStore`, and `FileLogReader` in `backend/file/`.
- [x] Optimize `FileLogReader` with `batchSettler`, batched `pread()`, ping-pong `pwrite()` cursors, and page-aligned `mmap` for oversized (`> 256 KiB`) records.
- [x] Move IEEE 802.3 CRC32 into `Common::Hash::crc32` (`common/include/common/hash/Crc32.hpp`) with ARM64 hardware acceleration and portable slicing-by-8.
- [x] Implement `Core::Io::FileType`, `Core::Io::PayloadFile`, and `Core::Io::PayloadFileMaterializer` in `core/`.
- [x] Update `FileBackend` default mode to `"log"` and default path to `/tmp/proxy_file_<name>`.
- [x] Add `PXLG` tailing, wait-for-channel startup, SHM v6 `512`-byte header handling, and transport header display to `tools/proxy_runner/wiretap.py` and `tools/proxyctl/commands/inspect.py`.
- [x] Add unit tests in `test/TestFileBackend.cpp`, `test/TestPayloadFileMaterializer.cpp`, `test/common/Crc32Test.cpp`, and `test/test_wiretap.py`.
