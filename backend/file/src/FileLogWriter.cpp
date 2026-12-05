#include "FileLogWriter.hpp"
#include "FileLogFormat.hpp"
#include "common/hash/Crc32.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <sys/uio.h>
#include <unistd.h>

namespace Proxy::Backend::File {

namespace {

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

            auto consumed = static_cast<std::size_t>(written);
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

    bool writeAllBytes(int fd, const std::byte* data, std::size_t len, std::error_code& outError) noexcept
    {
        std::size_t total = 0;
        while (total < len) {
            const ssize_t n = ::write(fd, data + total, len - total);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                outError = std::error_code(errno, std::generic_category());
                return false;
            }
            total += static_cast<std::size_t>(n);
        }
        return true;
    }

} // namespace

FileLogWriter::FileLogWriter(int dirFd, std::size_t maxSegmentBytes)
    : m_dirFd(dirFd)
    , m_maxSegmentBytes(std::max<std::size_t>(
          maxSegmentBytes, FileLogHeader::kEncodedSize + LogRecordHeader::kEncodedSize))
{
}

bool FileLogWriter::openNextSegmentLocked(std::error_code& outError) noexcept
{
    if (m_dirFd < 0) {
        outError = std::make_error_code(std::errc::bad_file_descriptor);
        return false;
    }

    char fileName[32];
    FileLogFormat::formatSegmentFileName(fileName, m_nextSegmentId);

    int openFlags = O_WRONLY | O_CREAT | O_EXCL | O_APPEND;
#ifdef O_CLOEXEC
    openFlags |= O_CLOEXEC;
#endif
    Common::Io::UniqueFd fd(::openat(m_dirFd, fileName, openFlags, 0644));
    if (!fd) {
        outError = std::error_code(errno, std::generic_category());
        return false;
    }

    std::byte headerBuf[FileLogHeader::kEncodedSize];
    FileLogHeader { }.encode(headerBuf);
    if (!writeAllBytes(fd.get(), headerBuf, sizeof(headerBuf), outError)) {
        fd.reset();
        (void)::unlinkat(m_dirFd, fileName, 0);
        return false;
    }

    m_activeFd = std::move(fd);
    ++m_nextSegmentId;
    m_currentOffset = FileLogHeader::kEncodedSize;
    m_recordsInSegment = 0;
    return true;
}

bool FileLogWriter::sealActiveSegmentLocked(std::error_code& outError) noexcept
{
    if (!m_activeFd) {
        return true;
    }

    std::byte sentinelBuf[LogRecordHeader::kEncodedSize];
    LogRecordHeader::makeSeal().encode(sentinelBuf);
    if (!writeAllBytes(m_activeFd.get(), sentinelBuf, sizeof(sentinelBuf), outError)) {
        return false;
    }

    m_activeFd.reset();
    m_currentOffset = 0;
    m_recordsInSegment = 0;
    return true;
}

bool FileLogWriter::ensureActiveSegmentLocked(std::error_code& outError) noexcept
{
    if (!m_initialized) {
        const auto existing = FileLogFormat::listSegmentIds(m_dirFd);
        if (!existing.empty()) {
            // Start a fresh segment on restart so we never append past a potentially torn tail.
            m_nextSegmentId = existing.back() + 1;
        }
        m_initialized = true;
    }
    return m_activeFd ? true : openNextSegmentLocked(outError);
}

bool FileLogWriter::append(Common::Compat::span<const std::byte> message, std::error_code& outError)
{
    const Common::Compat::span<const std::byte> single[1] = { message };
    return appendBatch(Common::Compat::span<const Common::Compat::span<const std::byte>>(single, 1), outError) == 1;
}

std::size_t FileLogWriter::appendBatch(
    Common::Compat::span<const Common::Compat::span<const std::byte>> messages,
    std::error_code& outError)
{
    if (messages.empty()) {
        return 0;
    }

    for (const auto& msg : messages) {
        if (msg.size() >= LogRecordHeader::kSealSentinelLength) {
            outError = std::make_error_code(std::errc::message_size);
            return 0;
        }
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    if (!ensureActiveSegmentLocked(outError)) {
        return 0;
    }

    constexpr std::size_t kChunkFrames = 64;
    std::array<std::byte[LogRecordHeader::kEncodedSize], kChunkFrames> hdrBufs { };
    std::array<struct iovec, kChunkFrames * 2> iovs { };

    std::size_t sent = 0;
    while (sent < messages.size()) {
        std::size_t chunkCount = 0;
        std::size_t projectedOffset = m_currentOffset;
        const std::size_t maxChunk = std::min(kChunkFrames, messages.size() - sent);

        while (chunkCount < maxChunk) {
            const std::size_t recordBytes = LogRecordHeader::kEncodedSize + messages[sent + chunkCount].size();
            if ((m_recordsInSegment + chunkCount) > 0 && (projectedOffset + recordBytes) > m_maxSegmentBytes) {
                break;
            }
            projectedOffset += recordBytes;
            ++chunkCount;
        }

        if (chunkCount == 0) {
            if (!sealActiveSegmentLocked(outError) || !openNextSegmentLocked(outError)) {
                return sent;
            }
            continue;
        }

        int iovCount = 0;
        for (std::size_t i = 0; i < chunkCount; ++i) {
            const auto& msg = messages[sent + i];
            const LogRecordHeader recHdr {
                .length = static_cast<std::uint32_t>(msg.size()),
                .crc32 = Common::Hash::crc32(msg),
            };
            recHdr.encode(hdrBufs[i]);

            iovs[iovCount].iov_base = hdrBufs[i];
            iovs[iovCount].iov_len = LogRecordHeader::kEncodedSize;
            ++iovCount;

            if (!msg.empty()) {
                iovs[iovCount].iov_base = const_cast<std::byte*>(msg.data());
                iovs[iovCount].iov_len = msg.size();
                ++iovCount;
            }
        }

        if (!writeAllIov(m_activeFd.get(), iovs.data(), iovCount, outError)) {
            return sent;
        }

        m_currentOffset = projectedOffset;
        m_recordsInSegment += chunkCount;
        sent += chunkCount;

        if (m_currentOffset >= m_maxSegmentBytes) {
            if (!sealActiveSegmentLocked(outError)) {
                return sent;
            }
            if (sent < messages.size() && !openNextSegmentLocked(outError)) {
                return sent;
            }
        }
    }

    return sent;
}

} // namespace Proxy::Backend::File
