#pragma once

#include "backend/shm/ShmRingBuffer.hpp"
#include "common/io/UniqueFd.hpp"
#include <functional>
#include <string>

namespace Proxy::Backend::Shm {

/**
 * @brief OS-kernel advisory lock helper (`flock`) for zero-hot-path-cost peer liveness tracking.
 *
 * Uses separate sidecar lock files (`<shmPath>.prod.lock` and `<shmPath>.cons.lock`) rather than
 * POSIX `fcntl` byte-range locks so closing another file descriptor to the same inode within the
 * same process never accidentally drops a sibling channel's lock.
 *
 * Because the OS kernel automatically releases `flock` locks immediately upon process termination
 * (including `SIGKILL` and `SIGSEGV`), a restarting peer can safely detect whether any other peer
 * of the same role is still alive before performing cold-path recovery.
 */
class ShmPeerLock {
public:
    ShmPeerLock() noexcept = default;
    ~ShmPeerLock() noexcept;

    ShmPeerLock(const ShmPeerLock&) = delete;
    ShmPeerLock& operator=(const ShmPeerLock&) = delete;
    ShmPeerLock(ShmPeerLock&&) noexcept = default;
    ShmPeerLock& operator=(ShmPeerLock&&) noexcept = default;

    /**
     * @brief Attaches to the sidecar lock file for @p role and acquires a shared lock.
     *
     * Attempts a non-blocking exclusive lock (`LOCK_EX | LOCK_NB`) first. When exclusive
     * acquisition succeeds (meaning no other live peer of @p role exists), invokes @p onSolePeer
     * while holding `LOCK_EX` so recovery cannot race with another starting peer, then downgrades
     * to `LOCK_SH`.
     */
    bool acquire(
        const std::string& shmPath,
        ShmRingRole role,
        const std::function<void()>& onSolePeer);

    /**
     * @brief Cold-path check for whether any producer currently holds a lock on `<shmPath>.prod.lock`.
     *
     * Returns `true` if at least one producer is alive or if the lock file cannot be probed safely.
     */
    [[nodiscard]] bool hasLiveProducers() const noexcept;

    /**
     * @brief Releases any held role lock and closes the sidecar descriptor.
     */
    void release() noexcept;

private:
    std::string m_prodLockPath;
    Common::Io::UniqueFd m_roleLockFd;
};

} // namespace Proxy::Backend::Shm
