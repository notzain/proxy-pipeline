#include "core/io/PayloadFileMaterializer.hpp"
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <random>
#include <unistd.h>

namespace Core::Io {

namespace {

    void writeHex64(char* out, std::uint64_t value) noexcept
    {
        static constexpr char kHex[] = "0123456789abcdef";
        for (int shift = 60; shift >= 0; shift -= 4) {
            *out++ = kHex[(value >> shift) & 0x0Fu];
        }
    }

    std::uint64_t generateInstanceId() noexcept
    {
        try {
            std::random_device rd;
            const auto hi = static_cast<std::uint64_t>(rd());
            const auto lo = static_cast<std::uint64_t>(rd());
            return (hi << 32) ^ lo ^ static_cast<std::uint64_t>(::getpid());
        } catch (...) {
            const auto now = static_cast<std::uint64_t>(
                std::chrono::steady_clock::now().time_since_epoch().count());
            return now ^ (static_cast<std::uint64_t>(::getpid()) << 32);
        }
    }

    int openDirectoryFd(const std::filesystem::path& dir) noexcept
    {
        int flags = O_RDONLY | O_DIRECTORY;
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
        return ::open(dir.c_str(), flags);
    }

    void unlinkStagedFile(void* /*ctx*/, const std::filesystem::path& path) noexcept
    {
        if (!path.empty()) {
            (void)::unlink(path.c_str());
        }
    }

} // namespace

std::filesystem::path PayloadFileMaterializer::defaultStagingDirectory()
{
    std::error_code ec;
    const std::filesystem::path devShm("/dev/shm");
    if (std::filesystem::is_directory(devShm, ec) && ::access(devShm.c_str(), W_OK | X_OK) == 0) {
        return devShm / "proxy_payloads";
    }
    return std::filesystem::temp_directory_path(ec) / "proxy_payloads";
}

std::string PayloadFileMaterializer::sanitizeExtension(std::string_view ext)
{
    if (ext.empty()) {
        return { };
    }

    std::string out;
    out.reserve(ext.size() + 1);
    if (ext.front() != '.') {
        out.push_back('.');
    }

    for (const char c : ext) {
        const auto uc = static_cast<unsigned char>(c);
        if (std::isalnum(uc) || c == '.' || c == '_' || c == '-') {
            // Collapse consecutive dots to prevent ".." traversal segments.
            if (c == '.' && !out.empty() && out.back() == '.') {
                continue;
            }
            out.push_back(c);
        }
    }

    if (out == ".") {
        return { };
    }
    return out;
}

PayloadFileMaterializer::PayloadFileMaterializer(std::filesystem::path stagingDir)
    : m_stagingDir(stagingDir.empty() ? defaultStagingDirectory() : std::move(stagingDir))
    , m_instanceId(generateInstanceId())
{
    std::error_code ec;
    std::filesystem::create_directories(m_stagingDir, ec);
    m_dirFd.reset(openDirectoryFd(m_stagingDir));
}

Common::Types::Result<PayloadFile, MaterializeError> PayloadFileMaterializer::materialize(
    Common::Compat::span<const std::byte> payload,
    PayloadFileOptions options) const
{
    if (!m_dirFd) {
        return Common::Types::Result<PayloadFile, MaterializeError>::err(MaterializeError {
            .code = std::make_error_code(std::errc::bad_file_descriptor),
            .message = "Staging directory is unavailable: " + m_stagingDir.string(),
        });
    }

    std::string_view extHint = options.extensionHint;
    if (extHint.empty() && options.autoDetectExtension) {
        const FileType detected = detectFileType(payload, options.detectCandidates);
        extHint = detected.extension;
    }
    const std::string ext = sanitizeExtension(extHint);

    const std::uint64_t seq = m_sequence.fetch_add(1, std::memory_order_relaxed);
    char prefixBuf[40];
    // "p_" (2) + 16 hex + "_" (1) + 16 hex = 35 chars.
    prefixBuf[0] = 'p';
    prefixBuf[1] = '_';
    writeHex64(prefixBuf + 2, m_instanceId);
    prefixBuf[18] = '_';
    writeHex64(prefixBuf + 19, seq);
    prefixBuf[35] = '\0';

    std::string fileName(prefixBuf, 35);
    fileName += ext;

    int openFlags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
    openFlags |= O_CLOEXEC;
#endif
    const mode_t mode = (options.access == PayloadAccess::ReadOnly) ? 0600 : 0600;
    Common::Io::UniqueFd fd(::openat(m_dirFd.get(), fileName.c_str(), openFlags, mode));
    if (!fd) {
        const int err = errno;
        return Common::Types::Result<PayloadFile, MaterializeError>::err(MaterializeError {
            .code = std::error_code(err, std::generic_category()),
            .message = std::string("Failed to create staged payload file: ") + std::strerror(err),
        });
    }

    const std::byte* cursor = payload.data();
    std::size_t remaining = payload.size();
    while (remaining > 0) {
        const ssize_t written = ::write(fd.get(), cursor, remaining);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            const int err = errno;
            fd.reset();
            (void)::unlinkat(m_dirFd.get(), fileName.c_str(), 0);
            return Common::Types::Result<PayloadFile, MaterializeError>::err(MaterializeError {
                .code = std::error_code(err, std::generic_category()),
                .message = std::string("Failed to write staged payload file: ") + std::strerror(err),
            });
        }
        cursor += written;
        remaining -= static_cast<std::size_t>(written);
    }

    if (::close(fd.release()) != 0) {
        const int err = errno;
        (void)::unlinkat(m_dirFd.get(), fileName.c_str(), 0);
        return Common::Types::Result<PayloadFile, MaterializeError>::err(MaterializeError {
            .code = std::error_code(err, std::generic_category()),
            .message = std::string("Failed to close staged payload file: ") + std::strerror(err),
        });
    }

    return Common::Types::Result<PayloadFile, MaterializeError>::ok(
        PayloadFile(m_stagingDir / fileName, payload.size(), nullptr, &unlinkStagedFile));
}

Common::Types::Result<PayloadFile, MaterializeError> PayloadFileMaterializer::materialize(
    const ::Backend::MessageView& message,
    PayloadFileOptions options) const
{
    return materialize(message.payload(), options);
}

} // namespace Core::Io
