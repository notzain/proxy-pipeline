#include "backend/shm/sync/ShmSignaler.hpp"
#include "common/compat/CpuPause.hpp"
#include <algorithm>
#include <chrono>
#include <limits>
#include <thread>

#if defined(__linux__)
#include <ctime>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace Proxy::Backend::Shm {

void ShmSignaler::init(ShmSyncBlock* sync) noexcept
{
    if (!sync) {
        return;
    }
    sync->sequence.store(0, std::memory_order_release);
    sync->waiters.store(0, std::memory_order_release);
}

void ShmSignaler::notifyOne(ShmSyncBlock* sync) noexcept
{
    if (!sync) {
        return;
    }
    sync->sequence.fetch_add(1, std::memory_order_release);
#if defined(__linux__)
    ::syscall(SYS_futex, &sync->sequence, FUTEX_WAKE, 1, nullptr, nullptr, 0);
#endif
}

void ShmSignaler::notifyAll(ShmSyncBlock* sync) noexcept
{
    if (!sync) {
        return;
    }
    sync->sequence.fetch_add(1, std::memory_order_release);
#if defined(__linux__)
    ::syscall(SYS_futex, &sync->sequence, FUTEX_WAKE, std::numeric_limits<int>::max(), nullptr, nullptr, 0);
#endif
}

void ShmSignaler::notifyOneIfWaiting(ShmSyncBlock* sync) noexcept
{
    if (!sync) {
        return;
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (sync->waiters.load(std::memory_order_relaxed) > 0) {
        notifyOne(sync);
    }
}

std::uint32_t ShmSignaler::prepareWait(const ShmSyncBlock* sync) noexcept
{
    if (!sync) {
        return 0;
    }
    return sync->sequence.load(std::memory_order_acquire);
}

bool ShmSignaler::waitFrom(ShmSyncBlock* sync, std::uint32_t expectedSeq, Timeout timeout) noexcept
{
    if (!sync) {
        return false;
    }
    if (sync->sequence.load(std::memory_order_acquire) != expectedSeq) {
        return true;
    }
    if (timeout.count() <= 0) {
        return false;
    }

#if defined(__linux__)
    struct timespec ts { };
    ts.tv_sec = timeout.count() / 1000;
    ts.tv_nsec = (timeout.count() % 1000) * 1000000L;
    ::syscall(SYS_futex, &sync->sequence, FUTEX_WAIT, expectedSeq, &ts, nullptr, 0);
    return sync->sequence.load(std::memory_order_acquire) != expectedSeq;
#else
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    Common::Compat::SpinBackoff backoff(32, 8);
    auto sleepUs = std::chrono::microseconds(50);
    constexpr auto maxSleepUs = std::chrono::microseconds(500);

    while (sync->sequence.load(std::memory_order_acquire) == expectedSeq) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return false;
        }
        if (backoff.spinOnce()) {
            continue;
        }
        const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(deadline - now);
        if (remaining.count() <= 0) {
            return false;
        }
        std::this_thread::sleep_for(std::min(sleepUs, remaining));
        if (sleepUs < maxSleepUs) {
            sleepUs = std::min(sleepUs * 2, maxSleepUs);
        }
    }
    return true;
#endif
}

bool ShmSignaler::wait(ShmSyncBlock* sync, Timeout timeout) noexcept
{
    return waitFrom(sync, prepareWait(sync), timeout);
}

} // namespace Proxy::Backend::Shm
