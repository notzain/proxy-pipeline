#include "core/io/FileType.hpp"
#include <array>

namespace Core::Io {

bool FileType::matches(Common::Compat::span<const std::byte> payload) const noexcept
{
    return match != nullptr && match(payload);
}

bool FileType::matches(const ::Backend::MessageView& message) const noexcept
{
    return matches(message.payload());
}

bool matchZipSignature(Common::Compat::span<const std::byte> data) noexcept
{
    return matchMagic<0, 'P', 'K', 0x03, 0x04>(data)
        || matchMagic<0, 'P', 'K', 0x05, 0x06>(data)
        || matchMagic<0, 'P', 'K', 0x07, 0x08>(data);
}

bool matchMachOSignature(Common::Compat::span<const std::byte> data) noexcept
{
    return matchMagic<0, 0xFE, 0xED, 0xFA, 0xCE>(data)
        || matchMagic<0, 0xFE, 0xED, 0xFA, 0xCF>(data)
        || matchMagic<0, 0xCE, 0xFA, 0xED, 0xFE>(data)
        || matchMagic<0, 0xCF, 0xFA, 0xED, 0xFE>(data)
        || matchMagic<0, 0xCA, 0xFE, 0xBA, 0xBE>(data);
}

bool matchPeSignature(Common::Compat::span<const std::byte> data) noexcept
{
    if (!matchMagic<0, 'M', 'Z'>(data)) {
        return false;
    }
    // If large enough to carry the DOS header `e_lfanew` offset, verify the "PE\0\0" signature when in bounds.
    if (data.size() >= 64) {
        const std::uint32_t peOffset = static_cast<std::uint32_t>(data[60])
            | (static_cast<std::uint32_t>(data[61]) << 8)
            | (static_cast<std::uint32_t>(data[62]) << 16)
            | (static_cast<std::uint32_t>(data[63]) << 24);
        if (peOffset <= data.size() && (data.size() - peOffset) >= 4) {
            return data[peOffset] == std::byte { 'P' }
            && data[peOffset + 1] == std::byte { 'E' }
            && data[peOffset + 2] == std::byte { 0 }
            && data[peOffset + 3] == std::byte { 0 };
        }
    }
    return true;
}

Common::Compat::span<const FileType> defaultFileTypes() noexcept
{
    static constexpr std::array<FileType, 10> kDefaults {
        FileTypes::Png,
        FileTypes::Jpeg,
        FileTypes::Gif,
        FileTypes::Zip,
        FileTypes::Pdf,
        FileTypes::Elf,
        FileTypes::Pe,
        FileTypes::MachO,
        FileTypes::Gzip,
        FileTypes::Zstd,
    };
    return Common::Compat::span<const FileType>(kDefaults.data(), kDefaults.size());
}

FileType detectFileType(
    Common::Compat::span<const std::byte> payload,
    Common::Compat::span<const FileType> candidates) noexcept
{
    for (const auto& candidate : candidates) {
        if (candidate.matches(payload)) {
            return candidate;
        }
    }
    return FileTypes::Unknown;
}

FileType detectFileType(
    const ::Backend::MessageView& message,
    Common::Compat::span<const FileType> candidates) noexcept
{
    return detectFileType(message.payload(), candidates);
}

} // namespace Core::Io
