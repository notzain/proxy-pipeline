#pragma once

#include "FileLogCursorStore.hpp"
#include "backend/memory/StagedPoolWindow.hpp"
#include "backend/message/IngressFrame.hpp"
#include "common/compat/Span.hpp"
#include "common/io/UniqueFd.hpp"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string_view>
#include <system_error>

namespace Proxy::Backend::File {

struct LogInFlightState;

/**
 * @brief Segmented append-only log consumer with per-consumer persistent crash-recovery cursors.
 *
 * Reads validated `[length][crc32][payload]` records from `log_<id>.seg` files starting at the
 * persisted `LogCursor`. Tracks in-flight leases and advances the persisted cursor only across the
 * contiguous settled (Ack/Reject) high-water mark, reclaiming sealed segments once all consumers
 * in `cursors/` have moved past them.
 */
class FileLogReader {
public:
    FileLogReader(const std::filesystem::path& logDir, std::string_view consumerId);
    ~FileLogReader() noexcept = default;

    FileLogReader(const FileLogReader&) = delete;
    FileLogReader& operator=(const FileLogReader&) = delete;

    /**
     * @brief Reads up to `frames.size()` complete records into @p frames without blocking.
     *
     * @param frames Destination span of `IngressFrame`s to populate.
     * @param poolWindow Staged buffer pool window for zero-allocation payload storage.
     * @param outPoolUsed Set to the number of pool slots consumed from @p poolWindow.
     * @param outError Set on fatal I/O errors.
     * @return Number of frames populated (0 if at EOF / waiting for producer).
     */
    std::size_t readBatch(
        Common::Compat::span<::Backend::IngressFrame> frames,
        ::Backend::StagedPoolWindow<64>& poolWindow,
        std::size_t& outPoolUsed,
        std::error_code& outError);

    /**
     * @brief Returns true if there are unsettled records currently in flight.
     */
    [[nodiscard]] bool hasInFlight() const noexcept;

    /**
     * @brief Returns true if this reader currently has an open active segment it is tailing.
     */
    [[nodiscard]] bool isTailingActiveSegment() const noexcept;

private:
    bool ensureOpenSegment(std::error_code& outError);
    bool openSegment(std::uint64_t segmentId, std::uint64_t offset, std::error_code& outError);
    [[nodiscard]] bool hasNewerSegment() const;
    void advancePastSealedSegment(std::uint64_t sealedSegmentId);
    void applyPendingRewind();

    std::shared_ptr<LogInFlightState> m_state;
    Common::Io::UniqueFd m_currentFd;
    std::uint64_t m_currentSegmentId { 0 };
    std::uint64_t m_readOffset { 0 };
    std::uint64_t m_nextSeqId { 1 };
    bool m_hasPosition { false };
};

} // namespace Proxy::Backend::File
