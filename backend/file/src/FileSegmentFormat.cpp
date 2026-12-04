#include "FileSegmentFormat.hpp"
#include "common/io/UniqueFd.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <sys/uio.h>
#include <unistd.h>

namespace Proxy::Backend::File {

namespace {

    constexpr std::byte kMagic[4] = {
        std::byte { 'P' }, std::byte { 'X' }, std::byte { 'S' }, std::byte { 'G' }
    };

    void encodeU32LE(std::byte* dst, std::uint32_t value) noexcept
    {
        dst[0] = static_cast<std::byte>(value & 0xFFu);
        dst[1] = static_cast<std::byte>((value >> 8) & 0xFFu);
        dst[2] = static_cast<std::byte>((value >> 16) & 0xFFu);
        dst[3] = static_cast<std::byte>((value >> 24) & 0xFFu);
    }

    std::uint32_t decodeU32LE(const std::byte* src) noexcept
    {
        return static_cast<std::uint32_t>(src[0])
            | (static_cast<std::uint32_t>(src[1]) << 8)
            | (static_cast<std::uint32_t>(src[2]) << 16)
            | (static_cast<std::uint32_t>(src[3]) << 24);
    }

    void writeHex64(char* out, std::uint64_t value) noexcept
    {
        static constexpr char kHex[] = "0123456789abcdef";
        for (int shift = 60; shift >= 0; shift -= 4) {
            *out++ = kHex[(value >> shift) & 0x0Fu];
        }
    }

    bool writeAllIov(int fd, struct iovec* iovs, int iovCount, std::error_code& outError) noexcept
    {
        int idx = 0;
        while (idx < iovCount) {
            const ssize_t written = ::writev(fd, iovs + idx, iovCount - idx);
            if (written < 0) {
                if (errno == EINTR) {
                    continue;
                }
                outError = std::error_code(errno, std::generic_category());
                return false;
            }

            std::size_t consumed = static_cast<std::size_t>(written);
            while (idx < iovCount && consumed >= iovs[idx].iov_len) {
                consumed -= iovs[idx].iov_len;
                ++idx;
            }
            if (idx < iovCount && consumed > 0) {
                iovs[idx].iov_base = static_cast<char*>(iovs[idx].iov_base) + consumed;
                iovs[idx].iov_len -= consumed;
            }
        }
        return true;
    }

} // namespace

void FileSegmentFormat::formatSegmentFileNames(
    char (&buf)[64],
    std::uint64_t instanceId,
    std::uint64_t seq) noexcept
{
    // Layout: ".tmp_seg_" (9) + 16 hex + "_" (1) + 16 hex + ".seg" (4) + '\0' (1) = 47 bytes.
    std::memcpy(buf, ".tmp_seg_", 9);
    writeHex64(buf + 9, instanceId);
    buf[25] = '_';
    writeHex64(buf + 26, seq);
    std::memcpy(buf + 42, ".seg", 5);
}

bool FileSegmentFormat::writeSegment(
    int dirFd,
    const char* tmpName,
    const char* finalName,
    Common::Compat::span<const Common::Compat::span<const std::byte>> messages,
    std::error_code& outError) noexcept
{
    if (dirFd < 0) {
        outError = std::make_error_code(std::errc::bad_file_descriptor);
        return false;
    }
    if (messages.size() > std::numeric_limits<std::uint32_t>::max()) {
        outError = std::make_error_code(std::errc::value_too_large);
        return false;
    }
    for (const auto& msg : messages) {
        if (msg.size() > std::numeric_limits<std::uint32_t>::max()) {
            outError = std::make_error_code(std::errc::message_size);
            return false;
        }
    }

    int openFlags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
    openFlags |= O_CLOEXEC;
#endif
    Common::Io::UniqueFd fd(::openat(dirFd, tmpName, openFlags, 0644));
    if (!fd) {
        outError = std::error_code(errno, std::generic_category());
        return false;
    }

    std::byte header[kHeaderSize];
    std::memcpy(header, kMagic, 4);
    encodeU32LE(header + 4, kVersion);
    encodeU32LE(header + 8, static_cast<std::uint32_t>(messages.size()));

    // Flush in chunks of at most 64 messages (<= 129 iovecs, well under POSIX IOV_MAX).
    constexpr std::size_t kChunkFrames = 64;
    std::array<std::byte[4], kChunkFrames> lenBufs { };
    std::array<struct iovec, 1 + (kChunkFrames * 2)> iovs { };

    std::size_t offset = 0;
    bool headerPending = true;
    while (headerPending || offset < messages.size()) {
        int iovCount = 0;
        if (headerPending) {
            iovs[iovCount].iov_base = header;
            iovs[iovCount].iov_len = kHeaderSize;
            ++iovCount;
            headerPending = false;
        }

        const std::size_t count = std::min(kChunkFrames, messages.size() - offset);
        for (std::size_t i = 0; i < count; ++i) {
            const auto& msg = messages[offset + i];
            encodeU32LE(lenBufs[i], static_cast<std::uint32_t>(msg.size()));
            iovs[iovCount].iov_base = lenBufs[i];
            iovs[iovCount].iov_len = 4;
            ++iovCount;

            if (!msg.empty()) {
                iovs[iovCount].iov_base = const_cast<std::byte*>(msg.data());
                iovs[iovCount].iov_len = msg.size();
                ++iovCount;
            }
        }
        offset += count;

        if (!writeAllIov(fd.get(), iovs.data(), iovCount, outError)) {
            fd.reset();
            (void)::unlinkat(dirFd, tmpName, 0);
            return false;
        }
    }

    if (::close(fd.release()) != 0) {
        outError = std::error_code(errno, std::generic_category());
        (void)::unlinkat(dirFd, tmpName, 0);
        return false;
    }

    if (::renameat(dirFd, tmpName, dirFd, finalName) != 0) {
        outError = std::error_code(errno, std::generic_category());
        (void)::unlinkat(dirFd, tmpName, 0);
        return false;
    }

    return true;
}

bool FileSegmentFormat::parseSegment(
    Common::Compat::span<const std::byte> segmentBytes,
    std::vector<Common::Compat::span<const std::byte>>& outFrames)
{
    outFrames.clear();
    if (segmentBytes.size() < kHeaderSize) {
        return false;
    }
    if (std::memcmp(segmentBytes.data(), kMagic, 4) != 0) {
        return false;
    }
    if (decodeU32LE(segmentBytes.data() + 4) != kVersion) {
        return false;
    }

    const std::uint32_t frameCount = decodeU32LE(segmentBytes.data() + 8);
    // Sanity bound: every frame needs at least a 4-byte length prefix.
    if (frameCount > (segmentBytes.size() - kHeaderSize) / 4) {
        return false;
    }

    outFrames.reserve(frameCount);
    std::size_t pos = kHeaderSize;
    for (std::uint32_t i = 0; i < frameCount; ++i) {
        if (segmentBytes.size() - pos < 4) {
            outFrames.clear();
            return false;
        }
        const std::uint32_t payloadLen = decodeU32LE(segmentBytes.data() + pos);
        pos += 4;
        if (segmentBytes.size() - pos < payloadLen) {
            outFrames.clear();
            return false;
        }
        outFrames.emplace_back(segmentBytes.data() + pos, payloadLen);
        pos += payloadLen;
    }

    if (pos != segmentBytes.size()) {
        outFrames.clear();
        return false;
    }
    return true;
}

} // namespace Proxy::Backend::File
