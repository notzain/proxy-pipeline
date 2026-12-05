#pragma once

#include "common/compat/Span.hpp"
#include "common/io/UniqueFd.hpp"
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <system_error>

namespace Proxy::Backend::File {

/**
 * @brief Append-only producer for `PXLG` segmented log files (`log_<id>.seg`).
 *
 * Appends length- and CRC32-prefixed messages sequentially using `writev()`. When the active
 * segment reaches `maxSegmentBytes`, appends a seal sentinel and rolls to the next segment ID.
 * Thread-safe for concurrent `append()` / `appendBatch()` calls.
 */
class FileLogWriter {
public:
    FileLogWriter(int dirFd, std::size_t maxSegmentBytes);
    ~FileLogWriter() noexcept = default;

    FileLogWriter(const FileLogWriter&) = delete;
    FileLogWriter& operator=(const FileLogWriter&) = delete;

    /**
     * @brief Appends a single message to the active log segment, rolling if needed.
     */
    bool append(Common::Compat::span<const std::byte> message, std::error_code& outError);

    /**
     * @brief Appends a batch of messages to the log, rolling segments as the size limit is reached.
     *
     * @return Number of messages successfully appended.
     */
    std::size_t appendBatch(
        Common::Compat::span<const Common::Compat::span<const std::byte>> messages,
        std::error_code& outError);

private:
    bool ensureActiveSegmentLocked(std::error_code& outError) noexcept;
    bool openNextSegmentLocked(std::error_code& outError) noexcept;
    bool sealActiveSegmentLocked(std::error_code& outError) noexcept;

    int m_dirFd { -1 };
    std::size_t m_maxSegmentBytes { 16ULL * 1024ULL * 1024ULL };
    std::mutex m_mutex;
    Common::Io::UniqueFd m_activeFd;
    std::uint64_t m_nextSegmentId { 1 };
    std::size_t m_currentOffset { 0 };
    std::size_t m_recordsInSegment { 0 };
    bool m_initialized { false };
};

} // namespace Proxy::Backend::File
