#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace Proxy::Backend::File {

/**
 * @brief On-disk framing mode for FileBackend channels.
 *
 * Modes are strictly separated per channel directory:
 * - `File`: One raw file (`.dat`) per message; any non-hidden regular file in the directory is a single message.
 * - `Batch`: Packed `PXSG` segment files (`.seg`) containing N length-prefixed messages, written with `writev()`.
 * - `Log`: Append-only `PXLG` segmented log files (`log_<id>.seg`) with per-consumer persistent cursors
 *   (`cursors/<consumer_id>.cur`) for crash recovery and multi-consumer reclamation.
 */
enum class FileTransportMode : std::uint8_t {
    File,
    Batch,
    Log
};

/**
 * @brief Returns the canonical lowercase config/log name for @p mode.
 */
[[nodiscard]] inline constexpr const char* toString(FileTransportMode mode) noexcept
{
    switch (mode) {
    case FileTransportMode::Batch:
        return "batch";
    case FileTransportMode::Log:
        return "log";
    case FileTransportMode::File:
        return "file";
    }
    return "file";
}

/**
 * @brief Configuration options specific to `FileTransportMode::Log`.
 */
struct FileLogOptions {
    /** Maximum size in bytes of an active log segment before sealing and rolling to the next segment. */
    std::size_t maxSegmentBytes { 16ULL * 1024ULL * 1024ULL };
    /** Stable consumer identifier used to name the per-consumer cursor file (`cursors/<consumerId>.cur`). */
    std::string consumerId;
};

} // namespace Proxy::Backend::File
