#include "ShmPeerLock.hpp"
#include "log/Log.hpp"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>

namespace Proxy::Backend::Shm {

namespace {

    Common::Io::UniqueFd openLockFile(const std::string& path) noexcept
    {
        int flags = O_RDWR | O_CREAT;
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
        flags |= O_NOFOLLOW;
#endif
        return Common::Io::UniqueFd(::open(path.c_str(), flags, S_IRUSR | S_IWUSR));
    }

} // namespace

ShmPeerLock::~ShmPeerLock() noexcept
{
    release();
}

bool ShmPeerLock::acquire(
    const std::string& shmPath,
    ShmRingRole role,
    const std::function<void()>& onSolePeer)
{
    release();
    m_prodLockPath = shmPath + ".prod.lock";

    if (role == ShmRingRole::Unspecified) {
        return true;
    }

    const std::string& rolePath = (role == ShmRingRole::Producer)
        ? m_prodLockPath
        : (shmPath + ".cons.lock");

    Common::Io::UniqueFd fd = openLockFile(rolePath);
    if (!fd.isValid()) {
        PROXY_LOG_WARN("Failed to open SHM peer lock '{lockPath}': {errorMessage}",
            rolePath, std::strerror(errno));
        return false;
    }

    // Try exclusive non-blocking lock first: succeeds iff zero other peers of this role are alive.
    if (::flock(fd.get(), LOCK_EX | LOCK_NB) == 0) {
        if (onSolePeer) {
            onSolePeer();
        }
        // Downgrade to shared lock so additional peers of the same role can attach concurrently.
        while (::flock(fd.get(), LOCK_SH) != 0) {
            if (errno == EINTR) {
                continue;
            }
            PROXY_LOG_WARN("Failed to downgrade SHM peer lock '{lockPath}': {errorMessage}",
                rolePath, std::strerror(errno));
            return false;
        }
        m_roleLockFd = std::move(fd);
        return true;
    }

    if (errno != EWOULDBLOCK && errno != EAGAIN) {
        PROXY_LOG_WARN("Failed to probe SHM peer lock '{lockPath}': {errorMessage}",
            rolePath, std::strerror(errno));
        return false;
    }

    // Another peer of the same role is alive; acquire shared lock (waits if peer is finishing recovery).
    while (::flock(fd.get(), LOCK_SH) != 0) {
        if (errno == EINTR) {
            continue;
        }
        PROXY_LOG_WARN("Failed to acquire shared SHM peer lock '{lockPath}': {errorMessage}",
            rolePath, std::strerror(errno));
        return false;
    }

    m_roleLockFd = std::move(fd);
    return true;
}

bool ShmPeerLock::hasLiveProducers() const noexcept
{
    if (m_prodLockPath.empty()) {
        return true;
    }

    Common::Io::UniqueFd fd = openLockFile(m_prodLockPath);
    if (!fd.isValid()) {
        return true;
    }

    if (::flock(fd.get(), LOCK_EX | LOCK_NB) == 0) {
        ::flock(fd.get(), LOCK_UN);
        return false;
    }

    return true;
}

void ShmPeerLock::release() noexcept
{
    if (m_roleLockFd.isValid()) {
        ::flock(m_roleLockFd.get(), LOCK_UN);
        m_roleLockFd.reset();
    }
    m_prodLockPath.clear();
}

} // namespace Proxy::Backend::Shm
