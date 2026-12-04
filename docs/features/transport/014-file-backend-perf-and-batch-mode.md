# 014: File Backend Performance Optimization & Batch Segment Mode

## 1. Overview & Problem Statement

`backend-file` previously suffered from two performance bottlenecks:
1. **High idle wakeup latency and per-message overhead**: `FileInputChannel` slept for a hardcoded `20 ms` whenever the watched directory was empty, re-scanned the entire directory via `std::filesystem::directory_iterator` on every `receiveBatch()`, allocated `FileLeaseContext` on the heap per message, and capped batches at `StagedPoolWindow<8>`. `FileOutputChannel` called `std::filesystem::create_directories()` on every `send()`, allocated paths with `fmt::format`, and double-buffered through `std::ofstream`.
2. **1-file-per-message metadata ceiling**: Even after removing userspace overhead, writing and unlinking one file per message incurs ~5 filesystem metadata transactions (`openat`, inode creation, `renameat`, `openat`, `unlinkat`), capping burst throughput at ~2.5k–13k msg/s on APFS.

This feature introduces:
- **Drop-in Tier 1 optimizations** for standard 1-file-per-message (`.dat`) operation, cutting idle wakeup latency by ~60–85× (from ~21.5 ms down to ~250–360 µs).
- **An opt-in `"batch"` mode (`PXSG` `.seg` segments)** toggled via `file.mode` / `channel.<name>.mode`, lifting burst throughput by ~15× (~30k–115k msg/s) while preserving per-message settlement and redelivery semantics.

---

## 2. Architecture & How It Works

```mermaid
flowchart LR
    subgraph Output["FileOutputChannel"]
        SB["send() / sendBatch()"] -->|"mode = file"| DAT["openat + write + close + renameat\n(.tmp_msg_*.dat -> msg_*.dat)"]
        SB -->|"mode = batch"| SEG["FileSegmentFormat::writeSegment()\nwritev() PXSG header + N frames\n(.tmp_seg_*.seg -> seg_*.seg)"]
    end

    subgraph Dir["Watched Directory (dirFd)"]
        DAT
        SEG
    end

    subgraph Input["FileInputChannel"]
        W["FileDirectoryWatcher\n(kqueue EVFILT_VNODE / inotify)"] -->|"wakes on write/rename"| Q["m_pendingFiles + dirFd readdir"]
        Q -->|"mode = file"| READ["openat + fstat + read / MappedFile::fromFd\n-> FileLeaseContext (ObjectPool)"]
        Q -->|"mode = batch"| PARSE["read / MappedFile::fromFd\n-> FileSegmentFormat::parseSegment()\n-> N zero-copy IngressFrames\nsharing SegmentLeaseState"]
    end
```

### Key Components
- **`FileDirectoryWatcher`** (`backend/file/src/FileDirectoryWatcher.hpp`, `backend/file/src/FileDirectoryWatcher.cpp`): Uses `kqueue` (`EVFILT_VNODE` + `NOTE_WRITE | NOTE_EXTEND | NOTE_ATTRIB | NOTE_LINK | NOTE_RENAME`) on macOS/BSD and `inotify` (`IN_MOVED_TO | IN_CLOSE_WRITE | IN_CREATE`) on Linux to block with sub-millisecond wakeup latency. On Linux, `inotify` hints are pushed directly into `m_pendingFiles`.
- **`dirfd`-Relative POSIX I/O**: Both `FileOutputChannel` and `FileInputChannel` hold a persistent directory `Common::Io::UniqueFd` (`m_dirFd`) and use `openat`, `fstat`, `read`, `write`, `renameat`, and `unlinkat`, avoiding repeated path resolution and `create_directories()` calls.
- **`Common::Io::MappedFile::fromFd`** (`common/include/common/io/MappedFile.hpp`): Maps an already-open file descriptor for oversized files without reopening by path.
- **`FileSegmentFormat`** (`backend/file/src/FileSegmentFormat.hpp`, `backend/file/src/FileSegmentFormat.cpp`): Little-endian 12-byte header (`"PXSG"`, version `1`, `frameCount`) followed by `[uint32_t length][payload]` records, written via `writev()` and sliced zero-copy into `IngressFrame`s.
- **Refcounted Segment Settlement** (`backend/file/src/FileInFlightRegistry.hpp`): `SegmentLeaseState` keeps the underlying `BufferPool` block or `MappedFile` alive until all sliced frames settle. Once `remainingFrames` hits zero, the `.seg` file is unlinked; if any individual frame settles with `Settlement::Release`, only that payload is re-emitted as a 1-frame `.seg` file.

---

## 3. Design Decisions

- **Strict Mode Separation (`file` vs. `batch`)**: Mixing `.dat` and `.seg` in the same directory via extension sniffing was rejected. In `file` mode, any external file dropped into the watch directory (even one ending in `.seg`) must be treated as a raw payload; conversely, in `batch` mode, receiving a non-`PXSG` file should fail loudly (`std::errc::bad_message`) rather than silently masking a producer/consumer config mismatch.
- **Rolling WAL Deferred**: A Kafka-style append-only WAL with consumer offset checkpoints was deferred because it introduces single-writer framing and offset compaction complexity already better served by `backend-shm` and `backend-uds`.

---

## 4. Concrete Examples

```toml
[backend]
type = "file"
"file.path" = "/tmp/proxy_watch"
"file.mode" = "batch" # "file" (default, 1 .dat per msg) or "batch" (PXSG .seg segments)

[channel.audit_in]
path = "/tmp/proxy_audit"
mode = "file" # Per-channel override
```

---

## 5. Checklist

- [x] Replace 20 ms polling sleep with OS-native `kqueue` / `inotify` `FileDirectoryWatcher`.
- [x] Convert `FileOutputChannel` and `FileInputChannel` to persistent `dirfd` + POSIX `openat`/`read`/`write`/`renameat`/`unlinkat`.
- [x] Add `Common::Io::MappedFile::fromFd` and `ObjectPool` recycling for lease contexts; bump `StagedPoolWindow<64>`.
- [x] Implement `FileTransportMode` (`file` / `batch`) and `FileSegmentFormat` (`PXSG` `writev` + zero-copy slicing + partial-release redelivery).
- [x] Add unit tests and `[.benchmark][file]` microbenchmark in `test/TestFileBackend.cpp`.
- [x] Update `docs/architecture/transport-and-channel-abstractions.md`.
