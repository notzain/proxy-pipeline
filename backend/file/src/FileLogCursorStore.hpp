#pragma once

#include "common/io/UniqueFd.hpp"
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace Proxy::Backend::File {

/**
 * @brief Persistent consumer read position inside a segmented append-only log.
 */
struct LogCursor {
    std::uint64_t segmentId { 0 };
    std::uint64_t byteOffset { 0 };
};

/**
 * @brief Manages per-consumer crash-recovery cursor files in `<logDir>/cursors/<consumerId>.cur`.
 *
 * Each consumer writes exclusively to its own cursor file via atomic write-and-rename so no two
 * consumers contend on the same file. Segment reclamation computes the minimum active segment ID
 * across all cursor files in `cursors/`.
 */
class FileLogCursorStore {
public:
    FileLogCursorStore(const std::filesystem::path& logDir, std::string_view consumerId);

    /**
     * @brief Loads this consumer's persisted cursor, or `std::nullopt` if none exists or is corrupt.
     */
    [[nodiscard]] std::optional<LogCursor> load() const noexcept;

    /**
     * @brief Atomically persists @p cursor to `<logDir>/cursors/<consumerId>.cur`.
     */
    bool save(LogCursor cursor) const noexcept;

    /**
     * @brief Returns the minimum `segmentId` across all valid `.cur` files in `cursors/`.
     *
     * Used to determine which sealed segments are safe to unlink without affecting any consumer.
     */
    [[nodiscard]] std::optional<std::uint64_t> minActiveSegmentId() const noexcept;

    [[nodiscard]] const std::string& consumerFileName() const noexcept { return m_cursorFileName; }

private:
    static std::string sanitizeConsumerId(std::string_view consumerId);
    static std::optional<LogCursor> readCursorFile(int dirFd, const char* fileName, std::uint64_t* outGeneration = nullptr) noexcept;
    bool ensureCursorFd() const noexcept;

    std::filesystem::path m_cursorsDir;
    Common::Io::UniqueFd m_cursorsDirFd;
    mutable Common::Io::UniqueFd m_cursorFd;
    mutable std::uint64_t m_generation { 0 };
    std::string m_cursorFileName;
};

} // namespace Proxy::Backend::File
