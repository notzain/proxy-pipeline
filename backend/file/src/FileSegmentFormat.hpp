#pragma once

#include "common/compat/Span.hpp"
#include <cstddef>
#include <cstdint>
#include <system_error>
#include <vector>

namespace Proxy::Backend::File {

/**
 * @brief Encoder and zero-copy decoder for `PXSG` batch segment files (`.seg`).
 *
 * Wire layout (all integers little-endian):
 * - Header (12 bytes): `magic[4]` ("PXSG"), `uint32_t version` (1), `uint32_t frameCount` (N)
 * - Body: N records of `[uint32_t length][length payload bytes]`
 */
class FileSegmentFormat {
public:
    static constexpr std::size_t kHeaderSize = 12;
    static constexpr std::uint32_t kVersion = 1;

    /**
     * @brief Writes @p messages as a single `PXSG` segment using `openat` + `writev` + `renameat`.
     *
     * @param dirFd Open directory file descriptor for the target directory.
     * @param tmpName Hidden temporary filename (e.g. ".tmp_seg_...").
     * @param finalName Published filename (e.g. "seg_...").
     * @param messages Message payloads to pack into the segment.
     * @param outError Populated with the OS error code on failure.
     * @return true if the segment was written and atomically published.
     */
    static bool writeSegment(
        int dirFd,
        const char* tmpName,
        const char* finalName,
        Common::Compat::span<const Common::Compat::span<const std::byte>> messages,
        std::error_code& outError) noexcept;

    /**
     * @brief Validates a `PXSG` segment buffer and slices it into zero-copy frame spans.
     *
     * @param segmentBytes Complete contents of a `.seg` file.
     * @param outFrames Destination vector populated with spans pointing into @p segmentBytes.
     * @return true if the header, version, and all frame bounds are valid.
     */
    static bool parseSegment(
        Common::Compat::span<const std::byte> segmentBytes,
        std::vector<Common::Compat::span<const std::byte>>& outFrames);

    /**
     * @brief Formats ".tmp_seg_<instanceId>_<seq>.seg" into @p buf without heap allocations.
     *
     * The published filename starts at `buf + 5` ("seg_<instanceId>_<seq>.seg").
     */
    static void formatSegmentFileNames(
        char (&buf)[64],
        std::uint64_t instanceId,
        std::uint64_t seq) noexcept;
};

} // namespace Proxy::Backend::File
