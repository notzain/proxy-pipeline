#pragma once

#include "common/compat/Span.hpp"
#include <cstddef>
#include <optional>
#include <string>

namespace Common::Io {

/**
 * @brief Move-only RAII private (copy-on-write) memory mapping of an entire file.
 *
 * Provides zero-copy access to file contents without consuming heap or pool memory. The mapping
 * remains valid after the underlying file is unlinked, and is unmapped on destruction.
 */
class MappedFile {
public:
    MappedFile() noexcept = default;
    ~MappedFile() noexcept;

    MappedFile(MappedFile&& other) noexcept;
    MappedFile& operator=(MappedFile&& other) noexcept;

    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

    /**
     * @brief Maps the file at @p path privately (read/write, copy-on-write).
     *
     * @return The mapping, or std::nullopt if the file cannot be opened, is empty, or mapping fails.
     */
    [[nodiscard]] static std::optional<MappedFile> open(const std::string& path) noexcept;

    /**
     * @brief Maps @p size bytes of an already-open file descriptor @p fd privately (copy-on-write).
     *
     * Does not take ownership of @p fd; the caller may close @p fd immediately after this call returns.
     *
     * @return The mapping, or std::nullopt if @p fd is invalid, @p size is 0, or mapping fails.
     */
    [[nodiscard]] static std::optional<MappedFile> fromFd(int fd, std::size_t size) noexcept;

    /**
     * @brief Maps @p path read/write with `MAP_SHARED`, exposing bytes starting at @p payloadOffset.
     *
     * @return The mapping, or std::nullopt if the file cannot be opened, is smaller than
     *         @p payloadOffset, or mapping fails.
     */
    [[nodiscard]] static std::optional<MappedFile> openShared(
        const std::string& path,
        std::size_t payloadOffset = 0,
        std::optional<std::size_t> expectedPayloadSize = std::nullopt) noexcept;

    /**
     * @brief Creates or truncates @p path and writes @p data via `ftruncate` + `mmap`.
     *
     * @return true if the file was written successfully, false otherwise.
     */
    [[nodiscard]] static bool write(
        const std::string& path,
        Common::Compat::span<const std::byte> data) noexcept;

    /**
     * @brief Returns a read-only span over the mapped bytes.
     */
    [[nodiscard]] Common::Compat::span<const std::byte> span() const noexcept;

    /**
     * @brief Returns a mutable span over the mapped bytes (writes are private to this process).
     */
    [[nodiscard]] Common::Compat::span<std::byte> span() noexcept;

    /**
     * @brief Returns the number of mapped bytes.
     */
    [[nodiscard]] std::size_t size() const noexcept;

    /**
     * @brief Returns the base address of the underlying `mmap` region (before any `payloadOffset`).
     */
    [[nodiscard]] std::byte* rawBase() noexcept;
    [[nodiscard]] const std::byte* rawBase() const noexcept;

private:
    MappedFile(std::byte* data, std::size_t size, std::size_t offset = 0) noexcept;
    void reset() noexcept;

    std::byte* m_data { nullptr };
    std::size_t m_size { 0 };
    std::size_t m_offset { 0 };
};

} // namespace Common::Io
