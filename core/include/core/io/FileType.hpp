#pragma once

#include "backend/message/MessageView.hpp"
#include "common/compat/Span.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace Core::Io {

/**
 * @brief Self-contained, extensible file-type descriptor bundling name, extension, and matcher.
 *
 * Designed as an open `constexpr` value type (matching `Core::Handler::HandlerProtocol`) so
 * handlers can define custom file formats locally without modifying `core/` headers.
 */
struct FileType {
    using MatcherFn = bool (*)(Common::Compat::span<const std::byte>) noexcept;

    std::string_view name { "unknown" };
    std::string_view extension { "" };
    MatcherFn match { nullptr };

    /**
     * @brief Returns true if @p payload matches this file type's signature.
     */
    [[nodiscard]] bool matches(Common::Compat::span<const std::byte> payload) const noexcept;

    /**
     * @brief Returns true if @p message's payload matches this file type's signature.
     */
    [[nodiscard]] bool matches(const ::Backend::MessageView& message) const noexcept;

    [[nodiscard]] constexpr bool isUnknown() const noexcept
    {
        return name.empty() || name == "unknown";
    }

    constexpr bool operator==(const FileType& other) const noexcept { return name == other.name; }
    constexpr bool operator!=(const FileType& other) const noexcept { return name != other.name; }
};

/**
 * @brief Compile-time helper for matching a fixed byte sequence at @p Offset in a payload.
 */
template <std::size_t Offset, std::uint8_t... Magic>
constexpr bool matchMagic(Common::Compat::span<const std::byte> data) noexcept
{
    constexpr std::array<std::uint8_t, sizeof...(Magic)> kMagic { Magic... };
    if (data.size() < Offset + kMagic.size()) {
        return false;
    }
    return std::memcmp(data.data() + Offset, kMagic.data(), kMagic.size()) == 0;
}

/**
 * @brief Structural matchers for formats with multiple valid magic signatures.
 */
[[nodiscard]] bool matchZipSignature(Common::Compat::span<const std::byte> data) noexcept;
[[nodiscard]] bool matchMachOSignature(Common::Compat::span<const std::byte> data) noexcept;
[[nodiscard]] bool matchPeSignature(Common::Compat::span<const std::byte> data) noexcept;

namespace FileTypes {
    inline constexpr FileType Unknown { "unknown", "", nullptr };
    inline constexpr FileType Png { "png", ".png", &matchMagic<0, 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A> };
    inline constexpr FileType Jpeg { "jpeg", ".jpg", &matchMagic<0, 0xFF, 0xD8, 0xFF> };
    inline constexpr FileType Gif { "gif", ".gif", &matchMagic<0, 'G', 'I', 'F', '8'> };
    inline constexpr FileType Zip { "zip", ".zip", &matchZipSignature };
    inline constexpr FileType Pdf { "pdf", ".pdf", &matchMagic<0, '%', 'P', 'D', 'F', '-'> };
    inline constexpr FileType Elf { "elf", "", &matchMagic<0, 0x7F, 'E', 'L', 'F'> };
    inline constexpr FileType Pe { "pe", ".exe", &matchPeSignature };
    inline constexpr FileType MachO { "macho", "", &matchMachOSignature };
    inline constexpr FileType Gzip { "gzip", ".gz", &matchMagic<0, 0x1F, 0x8B> };
    inline constexpr FileType Zstd { "zstd", ".zst", &matchMagic<0, 0x28, 0xB5, 0x2F, 0xFD> };
} // namespace FileTypes

/**
 * @brief Returns the ordered default table of built-in file types.
 */
[[nodiscard]] Common::Compat::span<const FileType> defaultFileTypes() noexcept;

/**
 * @brief Returns the first `FileType` in @p candidates that matches @p payload, or `FileTypes::Unknown`.
 */
[[nodiscard]] FileType detectFileType(
    Common::Compat::span<const std::byte> payload,
    Common::Compat::span<const FileType> candidates = defaultFileTypes()) noexcept;

/**
 * @brief Returns the first `FileType` in @p candidates that matches @p message's payload, or `FileTypes::Unknown`.
 */
[[nodiscard]] FileType detectFileType(
    const ::Backend::MessageView& message,
    Common::Compat::span<const FileType> candidates = defaultFileTypes()) noexcept;

} // namespace Core::Io
