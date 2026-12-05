#include "backend/file/FileOutputChannel.hpp"
#include "FileLogWriter.hpp"
#include "FileSegmentFormat.hpp"
#include "log/Log.hpp"
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <random>
#include <unistd.h>

namespace Proxy::Backend::File {

namespace {

    void writeHex64(char* out, std::uint64_t value) noexcept
    {
        static constexpr char kHex[] = "0123456789abcdef";
        for (int shift = 60; shift >= 0; shift -= 4) {
            *out++ = kHex[(value >> shift) & 0x0Fu];
        }
    }

    /**
     * @brief Formats ".tmp_msg_<instanceId>_<seq>.dat" into @p buf without heap allocations.
     *
     * The published filename starts at `buf + 5` ("msg_<instanceId>_<seq>.dat").
     */
    void formatMessageFileNames(char (&buf)[64], std::uint64_t instanceId, std::uint64_t seq) noexcept
    {
        // Layout: ".tmp_msg_" (9) + 16 hex + "_" (1) + 16 hex + ".dat" (4) + '\0' (1) = 47 bytes.
        std::memcpy(buf, ".tmp_msg_", 9);
        writeHex64(buf + 9, instanceId);
        buf[25] = '_';
        writeHex64(buf + 26, seq);
        std::memcpy(buf + 42, ".dat", 5);
    }

    int openDirectoryFd(const std::filesystem::path& dir) noexcept
    {
        int flags = O_RDONLY | O_DIRECTORY;
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
        return ::open(dir.c_str(), flags);
    }

    std::uint64_t generateInstanceId() noexcept
    {
        try {
            std::random_device rd;
            const std::uint64_t hi = static_cast<std::uint64_t>(rd());
            const std::uint64_t lo = static_cast<std::uint64_t>(rd());
            return (hi << 32) ^ lo ^ static_cast<std::uint64_t>(::getpid());
        } catch (...) {
            const auto now = static_cast<std::uint64_t>(
                std::chrono::steady_clock::now().time_since_epoch().count());
            return now ^ (static_cast<std::uint64_t>(::getpid()) << 32);
        }
    }

} // namespace

FileOutputChannel::FileOutputChannel(
    std::string name,
    std::filesystem::path outputDir,
    FileTransportMode mode,
    FileLogOptions logOptions)
    : ::Backend::IOutputChannel(std::move(name))
    , m_outputDir(std::move(outputDir))
    , m_mode(mode)
    , m_instanceId(generateInstanceId())
{
    std::error_code ec;
    std::filesystem::create_directories(m_outputDir, ec);
    m_dirFd.reset(openDirectoryFd(m_outputDir));
    if (m_mode == FileTransportMode::Log) {
        m_logWriter = std::make_unique<FileLogWriter>(m_dirFd.get(), logOptions.maxSegmentBytes);
    }
    PROXY_LOG_INFO("Configured output directory: '{directory}' (mode={mode})",
        m_outputDir.string(),
        toString(m_mode));
}

FileOutputChannel::~FileOutputChannel() = default;

bool FileOutputChannel::send(Common::Compat::span<const std::byte> message)
{
    if (m_mode == FileTransportMode::Log) {
        if (!m_logWriter) {
            return false;
        }
        std::error_code ec;
        if (!m_logWriter->append(message, ec)) {
            PROXY_LOG_ERROR_EVERY(std::chrono::seconds(5),
                "Failed to append log message in '{directory}': {errorMessage}",
                m_outputDir.string(), ec.message());
            return false;
        }
        return true;
    }

    if (m_mode == FileTransportMode::Batch) {
        const Common::Compat::span<const std::byte> single[1] = { message };
        return sendBatch(Common::Compat::span<const Common::Compat::span<const std::byte>>(single, 1)) == 1;
    }

    if (!m_dirFd) {
        PROXY_LOG_ERROR_EVERY(std::chrono::seconds(5),
            "Output directory descriptor is invalid for '{directory}'", m_outputDir.string());
        return false;
    }

    const std::uint64_t seq = m_sequence.fetch_add(1, std::memory_order_relaxed);
    char nameBuf[64];
    formatMessageFileNames(nameBuf, m_instanceId, seq);
    const char* const tmpName = nameBuf;
    const char* const finalName = nameBuf + 5;

    int openFlags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
    openFlags |= O_CLOEXEC;
#endif
    Common::Io::UniqueFd fd(::openat(m_dirFd.get(), tmpName, openFlags, 0644));
    if (!fd) {
        PROXY_LOG_ERROR_EVERY(std::chrono::seconds(5),
            "Failed to open temp message file '{fileName}' in '{directory}': {errorMessage}",
            tmpName, m_outputDir.string(), std::strerror(errno));
        return false;
    }

    const std::byte* cursor = message.data();
    std::size_t remaining = message.size();
    while (remaining > 0) {
        const ssize_t written = ::write(fd.get(), cursor, remaining);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            const int err = errno;
            fd.reset();
            (void)::unlinkat(m_dirFd.get(), tmpName, 0);
            PROXY_LOG_ERROR_EVERY(std::chrono::seconds(5),
                "Failed to write temp message file '{fileName}' in '{directory}': {errorMessage}",
                tmpName, m_outputDir.string(), std::strerror(err));
            return false;
        }
        cursor += written;
        remaining -= static_cast<std::size_t>(written);
    }

    if (::close(fd.release()) != 0) {
        const int err = errno;
        (void)::unlinkat(m_dirFd.get(), tmpName, 0);
        PROXY_LOG_ERROR_EVERY(std::chrono::seconds(5),
            "Failed to close temp message file '{fileName}' in '{directory}': {errorMessage}",
            tmpName, m_outputDir.string(), std::strerror(err));
        return false;
    }

    if (::renameat(m_dirFd.get(), tmpName, m_dirFd.get(), finalName) != 0) {
        const int err = errno;
        (void)::unlinkat(m_dirFd.get(), tmpName, 0);
        PROXY_LOG_ERROR_EVERY(std::chrono::seconds(5),
            "Failed to publish message file '{fileName}' in '{directory}': {errorMessage}",
            finalName, m_outputDir.string(), std::strerror(err));
        return false;
    }

    PROXY_LOG_DEBUG("Wrote message file '{fileName}'", finalName);
    return true;
}

std::size_t FileOutputChannel::sendBatch(
    Common::Compat::span<const Common::Compat::span<const std::byte>> messages)
{
    if (messages.empty()) {
        return 0;
    }

    if (m_mode == FileTransportMode::Log) {
        if (!m_logWriter) {
            return 0;
        }
        std::error_code ec;
        const std::size_t sent = m_logWriter->appendBatch(messages, ec);
        if (sent < messages.size() && ec) {
            PROXY_LOG_ERROR_EVERY(std::chrono::seconds(5),
                "Failed to append log batch in '{directory}': {errorMessage}",
                m_outputDir.string(), ec.message());
        }
        return sent;
    }

    if (m_mode == FileTransportMode::File) {
        std::size_t sent = 0;
        for (const auto& msg : messages) {
            if (!send(msg)) {
                break;
            }
            ++sent;
        }
        return sent;
    }

    if (!m_dirFd) {
        PROXY_LOG_ERROR_EVERY(std::chrono::seconds(5),
            "Output directory descriptor is invalid for '{directory}'", m_outputDir.string());
        return 0;
    }

    const std::uint64_t seq = m_sequence.fetch_add(1, std::memory_order_relaxed);
    char nameBuf[64];
    FileSegmentFormat::formatSegmentFileNames(nameBuf, m_instanceId, seq);
    const char* const tmpName = nameBuf;
    const char* const finalName = nameBuf + 5;

    std::error_code ec;
    if (!FileSegmentFormat::writeSegment(m_dirFd.get(), tmpName, finalName, messages, ec)) {
        PROXY_LOG_ERROR_EVERY(std::chrono::seconds(5),
            "Failed to write segment file '{fileName}' in '{directory}': {errorMessage}",
            finalName, m_outputDir.string(), ec.message());
        return 0;
    }

    PROXY_LOG_DEBUG("Wrote segment file '{fileName}' ({count} messages)", finalName, messages.size());
    return messages.size();
}

} // namespace Proxy::Backend::File
