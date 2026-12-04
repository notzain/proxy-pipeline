#include "common/io/MappedFile.hpp"
#include "common/io/UniqueFd.hpp"
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace Common::Io {

MappedFile::MappedFile(std::byte* data, std::size_t size, std::size_t offset) noexcept
    : m_data(data)
    , m_size(size)
    , m_offset(offset)
{
}

MappedFile::~MappedFile() noexcept
{
    reset();
}

MappedFile::MappedFile(MappedFile&& other) noexcept
    : m_data(std::exchange(other.m_data, nullptr))
    , m_size(std::exchange(other.m_size, 0))
    , m_offset(std::exchange(other.m_offset, 0))
{
}

MappedFile& MappedFile::operator=(MappedFile&& other) noexcept
{
    if (this != &other) {
        reset();
        m_data = std::exchange(other.m_data, nullptr);
        m_size = std::exchange(other.m_size, 0);
        m_offset = std::exchange(other.m_offset, 0);
    }
    return *this;
}

std::optional<MappedFile> MappedFile::open(const std::string& path) noexcept
{
    UniqueFd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
    if (!fd) {
        return std::nullopt;
    }

    struct stat st { };
    if (::fstat(fd.get(), &st) != 0 || st.st_size <= 0) {
        return std::nullopt;
    }

    const auto size = static_cast<std::size_t>(st.st_size);
    return fromFd(fd.get(), size);
}

std::optional<MappedFile> MappedFile::fromFd(int fd, std::size_t size) noexcept
{
    if (fd < 0 || size == 0) {
        return std::nullopt;
    }

    void* addr = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    if (addr == MAP_FAILED) {
        return std::nullopt;
    }
    return MappedFile(static_cast<std::byte*>(addr), size);
}

std::optional<MappedFile> MappedFile::openShared(
    const std::string& path,
    std::size_t payloadOffset,
    std::optional<std::size_t> expectedPayloadSize) noexcept
{
    UniqueFd fd(::open(path.c_str(), O_RDWR | O_CLOEXEC));
    if (!fd) {
        return std::nullopt;
    }

    struct stat st { };
    if (::fstat(fd.get(), &st) != 0 || st.st_size <= 0) {
        return std::nullopt;
    }

    const auto fileTotalSize = static_cast<std::size_t>(st.st_size);
    if (fileTotalSize < payloadOffset) {
        return std::nullopt;
    }

    const std::size_t payloadSize = expectedPayloadSize.value_or(fileTotalSize - payloadOffset);
    const std::size_t mapSize = payloadOffset + payloadSize;
    if (fileTotalSize < mapSize) {
        return std::nullopt;
    }

    void* addr = ::mmap(nullptr, mapSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd.get(), 0);
    if (addr == MAP_FAILED) {
        return std::nullopt;
    }
    return MappedFile(
        static_cast<std::byte*>(addr) + payloadOffset,
        payloadSize,
        payloadOffset);
}

bool MappedFile::write(
    const std::string& path,
    Common::Compat::span<const std::byte> data) noexcept
{
    // Write to a sibling temporary file via POSIX ::write() and atomically rename into place.
    // Avoids SIGBUS on ENOSPC (which mmap+memcpy triggers) and preserves any existing target on failure.
    const std::string tmpPath = path + ".tmp." + std::to_string(::getpid());
    int openFlags = O_WRONLY | O_CREAT | O_TRUNC;
#ifdef O_CLOEXEC
    openFlags |= O_CLOEXEC;
#endif
    UniqueFd fd(::open(tmpPath.c_str(), openFlags, S_IRUSR | S_IWUSR));
    if (!fd.isValid()) {
        return false;
    }

    const std::byte* cursor = data.data();
    std::size_t remaining = data.size();
    while (remaining > 0) {
        const ssize_t written = ::write(fd.get(), cursor, remaining);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            fd.reset();
            ::unlink(tmpPath.c_str());
            return false;
        }
        cursor += written;
        remaining -= static_cast<std::size_t>(written);
    }

    fd.reset();
    if (::rename(tmpPath.c_str(), path.c_str()) != 0) {
        ::unlink(tmpPath.c_str());
        return false;
    }
    return true;
}

Common::Compat::span<const std::byte> MappedFile::span() const noexcept
{
    return { m_data, m_size };
}

Common::Compat::span<std::byte> MappedFile::span() noexcept
{
    return { m_data, m_size };
}

std::size_t MappedFile::size() const noexcept
{
    return m_size;
}

std::byte* MappedFile::rawBase() noexcept
{
    return (m_data != nullptr) ? (m_data - m_offset) : nullptr;
}

const std::byte* MappedFile::rawBase() const noexcept
{
    return (m_data != nullptr) ? (m_data - m_offset) : nullptr;
}

void MappedFile::reset() noexcept
{
    if (m_data != nullptr) {
        ::munmap(m_data - m_offset, m_size + m_offset);
    }
    m_data = nullptr;
    m_size = 0;
    m_offset = 0;
}

} // namespace Common::Io
