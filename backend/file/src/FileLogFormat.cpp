#include "FileLogFormat.hpp"
#include "common/hash/Crc32.hpp"
#include <algorithm>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <unistd.h>

namespace Proxy::Backend::File {

namespace {

    constexpr std::byte kLogMagic[4] = {
        std::byte { 'P' }, std::byte { 'X' }, std::byte { 'L' }, std::byte { 'G' }
    };
    constexpr std::byte kCursorMagic[4] = {
        std::byte { 'P' }, std::byte { 'X' }, std::byte { 'C' }, std::byte { 'R' }
    };

    struct DirCloser {
        void operator()(DIR* dir) const noexcept
        {
            if (dir != nullptr) {
                ::closedir(dir);
            }
        }
    };

    void writeHex64(char* out, std::uint64_t value) noexcept
    {
        static constexpr char kHex[] = "0123456789abcdef";
        for (int shift = 60; shift >= 0; shift -= 4) {
            *out++ = kHex[(value >> shift) & 0x0Fu];
        }
    }

    std::optional<std::uint8_t> parseHexNibble(char c) noexcept
    {
        if (c >= '0' && c <= '9') {
            return static_cast<std::uint8_t>(c - '0');
        }
        if (c >= 'a' && c <= 'f') {
            return static_cast<std::uint8_t>(10 + (c - 'a'));
        }
        if (c >= 'A' && c <= 'F') {
            return static_cast<std::uint8_t>(10 + (c - 'A'));
        }
        return std::nullopt;
    }

} // namespace

void FileLogHeader::encode(std::byte (&dst)[kEncodedSize]) const noexcept
{
    std::memcpy(dst, kLogMagic, 4);
    FileLogFormat::encodeU32LE(dst + 4, version);
    FileLogFormat::encodeU32LE(dst + 8, reserved);
}

std::optional<FileLogHeader> FileLogHeader::decode(Common::Compat::span<const std::byte> src) noexcept
{
    if (src.size() < kEncodedSize || std::memcmp(src.data(), kLogMagic, 4) != 0) {
        return std::nullopt;
    }
    const std::uint32_t ver = FileLogFormat::decodeU32LE(src.data() + 4);
    if (ver != kCurrentVersion) {
        return std::nullopt;
    }
    return FileLogHeader {
        .version = ver,
        .reserved = FileLogFormat::decodeU32LE(src.data() + 8),
    };
}

void LogRecordHeader::encode(std::byte (&dst)[kEncodedSize]) const noexcept
{
    FileLogFormat::encodeU32LE(dst, length);
    FileLogFormat::encodeU32LE(dst + 4, crc32);
}

std::optional<LogRecordHeader> LogRecordHeader::decode(Common::Compat::span<const std::byte> src) noexcept
{
    if (src.size() < kEncodedSize) {
        return std::nullopt;
    }
    return LogRecordHeader {
        .length = FileLogFormat::decodeU32LE(src.data()),
        .crc32 = FileLogFormat::decodeU32LE(src.data() + 4),
    };
}

void LogCursorHeader::encode(std::byte (&dst)[kEncodedSize]) const noexcept
{
    std::memcpy(dst, kCursorMagic, 4);
    FileLogFormat::encodeU32LE(dst + 4, kCurrentVersion);
    FileLogFormat::encodeU64LE(dst + 8, generation);
    FileLogFormat::encodeU64LE(dst + 16, segmentId);
    FileLogFormat::encodeU64LE(dst + 24, byteOffset);
    const std::uint32_t crc = Common::Hash::crc32(
        Common::Compat::span<const std::byte>(dst, kEncodedSize - 4));
    FileLogFormat::encodeU32LE(dst + 32, crc);
}

std::optional<LogCursorHeader> LogCursorHeader::decode(Common::Compat::span<const std::byte> src) noexcept
{
    if (src.size() < kEncodedSize || std::memcmp(src.data(), kCursorMagic, 4) != 0) {
        return std::nullopt;
    }
    if (FileLogFormat::decodeU32LE(src.data() + 4) != kCurrentVersion) {
        return std::nullopt;
    }
    const std::uint32_t expectedCrc = FileLogFormat::decodeU32LE(src.data() + 32);
    const std::uint32_t actualCrc = Common::Hash::crc32(
        Common::Compat::span<const std::byte>(src.data(), kEncodedSize - 4));
    if (actualCrc != expectedCrc) {
        return std::nullopt;
    }
    return LogCursorHeader {
        .generation = FileLogFormat::decodeU64LE(src.data() + 8),
        .segmentId = FileLogFormat::decodeU64LE(src.data() + 16),
        .byteOffset = FileLogFormat::decodeU64LE(src.data() + 24),
    };
}

void FileLogFormat::encodeU32LE(std::byte* dst, std::uint32_t value) noexcept
{
    dst[0] = static_cast<std::byte>(value & 0xFFu);
    dst[1] = static_cast<std::byte>((value >> 8) & 0xFFu);
    dst[2] = static_cast<std::byte>((value >> 16) & 0xFFu);
    dst[3] = static_cast<std::byte>((value >> 24) & 0xFFu);
}

std::uint32_t FileLogFormat::decodeU32LE(const std::byte* src) noexcept
{
    return static_cast<std::uint32_t>(src[0])
        | (static_cast<std::uint32_t>(src[1]) << 8)
        | (static_cast<std::uint32_t>(src[2]) << 16)
        | (static_cast<std::uint32_t>(src[3]) << 24);
}

void FileLogFormat::encodeU64LE(std::byte* dst, std::uint64_t value) noexcept
{
    for (int i = 0; i < 8; ++i) {
        dst[i] = static_cast<std::byte>((value >> (i * 8)) & 0xFFu);
    }
}

std::uint64_t FileLogFormat::decodeU64LE(const std::byte* src) noexcept
{
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(src[i]) << (i * 8);
    }
    return value;
}

int FileLogFormat::openDirFd(const std::filesystem::path& dir) noexcept
{
    int flags = O_RDONLY | O_DIRECTORY;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    return ::open(dir.c_str(), flags);
}

void FileLogFormat::formatSegmentFileName(char (&buf)[32], std::uint64_t segmentId) noexcept
{
    // Layout: "log_" (4) + 16 hex + ".seg" (4) + '\0' (1) = 25 bytes.
    std::memcpy(buf, "log_", 4);
    writeHex64(buf + 4, segmentId);
    std::memcpy(buf + 20, ".seg", 5);
}

std::optional<std::uint64_t> FileLogFormat::parseSegmentId(std::string_view fileName) noexcept
{
    // Expected exact length: "log_" (4) + 16 hex + ".seg" (4) = 24 chars.
    if (fileName.size() != 24) {
        return std::nullopt;
    }
    if (fileName.substr(0, 4) != "log_" || fileName.substr(20, 4) != ".seg") {
        return std::nullopt;
    }
    std::uint64_t id = 0;
    for (std::size_t i = 0; i < 16; ++i) {
        const auto nibble = parseHexNibble(fileName[4 + i]);
        if (!nibble) {
            return std::nullopt;
        }
        id = (id << 4) | *nibble;
    }
    return id;
}

std::vector<std::uint64_t> FileLogFormat::listSegmentIds(int dirFd)
{
    std::vector<std::uint64_t> ids;
    if (dirFd < 0) {
        return ids;
    }

    int scanFlags = O_RDONLY | O_DIRECTORY;
#ifdef O_CLOEXEC
    scanFlags |= O_CLOEXEC;
#endif
    const int scanFd = ::openat(dirFd, ".", scanFlags);
    if (scanFd < 0) {
        return ids;
    }

    std::unique_ptr<DIR, DirCloser> dir(::fdopendir(scanFd));
    if (!dir) {
        ::close(scanFd);
        return ids;
    }

    while (const struct dirent* entry = ::readdir(dir.get())) {
        if (entry->d_name[0] == '\0' || entry->d_name[0] == '.') {
            continue;
        }
        if (const auto id = parseSegmentId(entry->d_name)) {
            ids.push_back(*id);
        }
    }

    std::sort(ids.begin(), ids.end());
    return ids;
}

} // namespace Proxy::Backend::File
