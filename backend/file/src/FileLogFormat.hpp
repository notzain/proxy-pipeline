#pragma once

#include "common/compat/Span.hpp"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string_view>
#include <vector>

namespace Proxy::Backend::File {

/**
 * @brief On-disk header at offset 0 of every `PXLG` append-only log segment (`log_<id>.seg`).
 *
 * Encoded little-endian (12 bytes): `magic[4]` ("PXLG"), `uint32_t version` (1), `uint32_t reserved` (0).
 */
struct FileLogHeader {
    static constexpr std::size_t kEncodedSize = 12;
    static constexpr std::uint32_t kCurrentVersion = 1;

    std::uint32_t version { kCurrentVersion };
    std::uint32_t reserved { 0 };

    void encode(std::byte (&dst)[kEncodedSize]) const noexcept;
    [[nodiscard]] static std::optional<FileLogHeader> decode(Common::Compat::span<const std::byte> src) noexcept;
};

/**
 * @brief Per-record prefix preceding every payload inside a `PXLG` segment.
 *
 * Encoded little-endian (8 bytes): `uint32_t length`, `uint32_t crc32`.
 * A sentinel with `length == kSealSentinelLength` marks a sealed segment that will not grow further.
 */
struct LogRecordHeader {
    static constexpr std::size_t kEncodedSize = 8;
    static constexpr std::uint32_t kSealSentinelLength = 0xFFFFFFFFu;

    std::uint32_t length { 0 };
    std::uint32_t crc32 { 0 };

    [[nodiscard]] constexpr bool isSealSentinel() const noexcept { return length == kSealSentinelLength; }
    [[nodiscard]] static constexpr LogRecordHeader makeSeal() noexcept { return { kSealSentinelLength, 0u }; }

    void encode(std::byte (&dst)[kEncodedSize]) const noexcept;
    [[nodiscard]] static std::optional<LogRecordHeader> decode(Common::Compat::span<const std::byte> src) noexcept;
};

/**
 * @brief Persistent per-consumer cursor record stored in `cursors/<consumerId>.cur`.
 *
 * Stored as two alternating (ping-pong) slots at offsets `0` and `kEncodedSize` so updates
 * require only a single `pwrite()` while remaining torn-write safe via `generation` + `crc32`.
 * Encoded little-endian (36 bytes): `magic[4]` ("PXCR"), `uint32_t version` (1),
 * `uint64_t generation`, `uint64_t segmentId`, `uint64_t byteOffset`, `uint32_t crc32`.
 */
struct LogCursorHeader {
    static constexpr std::size_t kEncodedSize = 36;
    static constexpr std::uint32_t kCurrentVersion = 1;

    std::uint64_t generation { 0 };
    std::uint64_t segmentId { 0 };
    std::uint64_t byteOffset { 0 };

    void encode(std::byte (&dst)[kEncodedSize]) const noexcept;
    [[nodiscard]] static std::optional<LogCursorHeader> decode(Common::Compat::span<const std::byte> src) noexcept;
};

/**
 * @brief Wire-encoding, checksum, and segment-directory helpers for `FileTransportMode::Log`.
 */
class FileLogFormat {
public:
    static void encodeU32LE(std::byte* dst, std::uint32_t value) noexcept;
    static std::uint32_t decodeU32LE(const std::byte* src) noexcept;
    static void encodeU64LE(std::byte* dst, std::uint64_t value) noexcept;
    static std::uint64_t decodeU64LE(const std::byte* src) noexcept;

    /**
     * @brief Opens a read-only `O_DIRECTORY | O_CLOEXEC` file descriptor for @p dir.
     */
    [[nodiscard]] static int openDirFd(const std::filesystem::path& dir) noexcept;

    /**
     * @brief Formats "log_<16-hex-id>.seg" into @p buf without heap allocations.
     */
    static void formatSegmentFileName(char (&buf)[32], std::uint64_t segmentId) noexcept;

    /**
     * @brief Parses a segment ID from a filename matching "log_<16-hex-id>.seg".
     */
    [[nodiscard]] static std::optional<std::uint64_t> parseSegmentId(std::string_view fileName) noexcept;

    /**
     * @brief Scans @p dirFd and returns all valid segment IDs in ascending order.
     */
    [[nodiscard]] static std::vector<std::uint64_t> listSegmentIds(int dirFd);
};

} // namespace Proxy::Backend::File
