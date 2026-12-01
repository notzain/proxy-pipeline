#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <utility>

namespace Proxy::Backend::Shm {

/**
 * @brief Cross-process signaling control block residing in shared memory.
 *
 * Uses two cache-line-isolated 32-bit atomics (`sequence` and `waiters`) with identical
 * layout across Linux and macOS/POSIX—no process-shared `pthread_mutex_t` or `pthread_cond_t`
 * that can deadlock permanently if a peer process crashes mid-wait.
 *
 * - Linux: `SYS_futex` (`FUTEX_WAIT` / `FUTEX_WAKE`) directly on `sequence`.
 * - macOS / other POSIX: lock-free monotonic adaptive backoff polling `sequence`.
 */
struct alignas(64) ShmSyncBlock {
    alignas(64) std::atomic<std::uint32_t> sequence { 0 };
    std::uint8_t sequencePadding[60] { 0 };

    alignas(64) std::atomic<std::uint32_t> waiters { 0 };
    std::uint8_t waitersPadding[60] { 0 };
};

static_assert(sizeof(ShmSyncBlock) == 128, "ShmSyncBlock must be exactly 128 bytes");
static_assert(std::atomic<std::uint32_t>::is_always_lock_free, "ShmSyncBlock atomics must be lock-free");

/**
 * @brief Cross-process kernel-bypass notifier and event waiter.
 */
class ShmSignaler {
public:
    using Timeout = std::chrono::milliseconds;

    /**
     * @brief Initializes the process-shared sync block in newly created shared memory.
     */
    static void init(ShmSyncBlock* sync) noexcept;

    /**
     * @brief Advances `sequence` and wakes one waiting peer across process boundaries.
     */
    static void notifyOne(ShmSyncBlock* sync) noexcept;

    /**
     * @brief Advances `sequence` and wakes all waiting peers across process boundaries.
     */
    static void notifyAll(ShmSyncBlock* sync) noexcept;

    /**
     * @brief Signals one waiting peer only if at least one waiter is currently registered.
     *
     * Issues a `seq_cst` fence before reading `waiters`, pairing with `waitUntil()`'s
     * `waiters.fetch_add(1, seq_cst)` before its predicate re-check to prevent lost wakeups
     * while avoiding unnecessary kernel transitions on active bursts.
     */
    static void notifyOneIfWaiting(ShmSyncBlock* sync) noexcept;

    /**
     * @brief Waits until @p ready returns true or @p timeout expires, managing waiter registration
     *        and sequence-checked sleep to prevent lost wakeups.
     */
    template <typename Pred>
    static bool waitUntil(ShmSyncBlock* sync, Pred&& ready, Timeout timeout) noexcept
    {
        if (ready()) {
            return true;
        }
        if (!sync) {
            return false;
        }
        const std::uint32_t seq = prepareWait(sync);
        sync->waiters.fetch_add(1, std::memory_order_seq_cst);
        const bool ok = [&]() {
            if (ready()) {
                return true;
            }
            waitFrom(sync, seq, timeout);
            return ready();
        }();
        sync->waiters.fetch_sub(1, std::memory_order_release);
        return ok;
    }

    /**
     * @brief Captures the current signal sequence before re-checking a wait condition.
     */
    static std::uint32_t prepareWait(const ShmSyncBlock* sync) noexcept;

    /**
     * @brief Waits for `sequence` to change from @p expectedSeq or until @p timeout expires.
     */
    static bool waitFrom(ShmSyncBlock* sync, std::uint32_t expectedSeq, Timeout timeout) noexcept;

    /**
     * @brief Waits for a notification signal or until @p timeout expires.
     */
    static bool wait(ShmSyncBlock* sync, Timeout timeout) noexcept;
};

} // namespace Proxy::Backend::Shm
