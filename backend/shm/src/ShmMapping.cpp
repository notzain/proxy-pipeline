#include "ShmMapping.hpp"
#include "log/Log.hpp"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace Proxy::Backend::Shm {

namespace {

    struct ScopedFlock {
        explicit ScopedFlock(int descriptor) noexcept
            : fd(descriptor)
        {
        }
        ~ScopedFlock() { unlock(); }

        void unlock() noexcept
        {
            if (fd >= 0) {
                ::flock(fd, LOCK_UN);
                fd = -1;
            }
        }

        int fd;
    };

    Common::Io::UniqueFd openAndLockFile(const std::string& path)
    {
        int openFlags = O_RDWR | O_CREAT;
#ifdef O_CLOEXEC
        openFlags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
        openFlags |= O_NOFOLLOW;
#endif
        Common::Io::UniqueFd fd(::open(path.c_str(), openFlags, S_IRUSR | S_IWUSR));
        if (!fd.isValid()) {
            PROXY_LOG_ERROR("Failed to open shared memory file '{filePath}': {errorMessage}", path, std::strerror(errno));
            return { };
        }
        if (::flock(fd.get(), LOCK_EX) != 0) {
            PROXY_LOG_ERROR("Failed to lock shared memory file '{filePath}': {errorMessage}", path, std::strerror(errno));
            return { };
        }
        return fd;
    }

    bool prepareFileSize(int fd, const std::string& path, std::size_t totalBytes, bool& outIsNewlyCreated)
    {
        struct stat st { };
        if (::fstat(fd, &st) != 0) {
            PROXY_LOG_ERROR("Failed to inspect shared memory file '{filePath}': {errorMessage}", path, std::strerror(errno));
            return false;
        }
        if (!S_ISREG(st.st_mode) || st.st_uid != ::geteuid()) {
            PROXY_LOG_ERROR("Shared memory path '{filePath}' is not a regular file owned by this user", path);
            return false;
        }
        if (::fchmod(fd, S_IRUSR | S_IWUSR) != 0) {
            PROXY_LOG_ERROR("Failed to restrict permissions on '{filePath}': {errorMessage}", path, std::strerror(errno));
            return false;
        }

        outIsNewlyCreated = (st.st_size == 0);
        if (outIsNewlyCreated) {
            if (::ftruncate(fd, static_cast<off_t>(totalBytes)) != 0) {
                PROXY_LOG_ERROR("Failed to truncate shared memory file '{filePath}': {errorMessage}",
                    path, std::strerror(errno), totalBytes);
                return false;
            }
            return true;
        }
        if (st.st_size < 0 || static_cast<std::uintmax_t>(st.st_size) != totalBytes) {
            PROXY_LOG_ERROR("Shared memory file '{filePath}' has an incompatible size", path);
            return false;
        }
        return true;
    }

} // namespace

ShmMapping::~ShmMapping() noexcept
{
    reset();
}

ShmMapping::ShmMapping(ShmMapping&& other) noexcept
    : m_fd(std::move(other.m_fd))
    , m_mapped(std::exchange(other.m_mapped, nullptr))
    , m_size(std::exchange(other.m_size, 0))
{
}

ShmMapping& ShmMapping::operator=(ShmMapping&& other) noexcept
{
    if (this != &other) {
        reset();
        m_fd = std::move(other.m_fd);
        m_mapped = std::exchange(other.m_mapped, nullptr);
        m_size = std::exchange(other.m_size, 0);
    }
    return *this;
}

bool ShmMapping::openOrCreate(
    const std::string& path,
    std::size_t totalBytes,
    const InitOrValidateFn& initOrValidate)
{
    reset();

    if (totalBytes == 0 || totalBytes > static_cast<std::size_t>(std::numeric_limits<off_t>::max())) {
        PROXY_LOG_ERROR("Shared memory mapping size unsupported for '{filePath}'", path, totalBytes);
        return false;
    }

    m_fd = openAndLockFile(path);
    if (!m_fd.isValid()) {
        return false;
    }

    ScopedFlock lock(m_fd.get());

    bool isNewlyCreated = false;
    if (!prepareFileSize(m_fd.get(), path, totalBytes, isNewlyCreated)) {
        lock.unlock();
        reset();
        return false;
    }

    void* mapped = ::mmap(nullptr, totalBytes, PROT_READ | PROT_WRITE, MAP_SHARED, m_fd.get(), 0);
    if (mapped == MAP_FAILED) {
        PROXY_LOG_ERROR("Failed to mmap shared memory file '{filePath}': {errorMessage}", path, std::strerror(errno));
        lock.unlock();
        reset();
        return false;
    }

    m_mapped = mapped;
    m_size = totalBytes;

    if (initOrValidate && !initOrValidate(static_cast<std::byte*>(m_mapped), isNewlyCreated)) {
        lock.unlock();
        reset();
        return false;
    }

    return true;
}

void ShmMapping::reset() noexcept
{
    if (m_mapped != nullptr && m_mapped != MAP_FAILED) {
        ::munmap(m_mapped, m_size);
    }
    m_mapped = nullptr;
    m_size = 0;
    m_fd.reset();
}

} // namespace Proxy::Backend::Shm
