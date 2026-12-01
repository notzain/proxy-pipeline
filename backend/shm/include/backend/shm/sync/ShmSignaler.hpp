#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <pthread.h>
#include <utility>

#if defined(__linux__)
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace Proxy::Backend::Shm {

/**
 * @brief Cross-process signaling control block residing in shared memory.
 *
 * Provides futex wait/wake on Linux (`SYS_futex`) and process-shared pthread
 * condition variables on macOS/POSIX (`pthread_mutexattr_setpshared`).
 */
struct alignas(64) ShmSyncBlock {
#if defined(__linux__)
    alignas(64) uint32_t futexVal { 0 };
    uint8_t padding[60] { 0 };
#else
    alignas(64) pthread_mutex_t mutex;
    alignas(64) pthread_cond_t cond;
    alignas(64) uint32_t signalSeq { 0 };
    uint8_t padding[60] { 0 };
#endif
    alignas(64) std::atomic<uint32_t> waiters { 0 };
    uint8_t waitersPadding[60] { 0 };
};

/**
 * @brief Cross-process kernel bypass notifier and event waiter.
 */
class ShmSignaler {
public:
    using Timeout = std::chrono::milliseconds;

    /**
     * @brief Initializes the process-shared sync block in newly created shared memory.
     *
     * @param sync Pointer to the shared memory sync block.
     */
    static void init(ShmSyncBlock* sync) noexcept;

    /**
     * @brief Signals waiting consumers or producers across process boundaries.
     *
     * @param sync Pointer to the shared memory sync block.
     */
    static void notifyOne(ShmSyncBlock* sync) noexcept;

    /**
     * @brief Signals all waiting consumers or producers across process boundaries.
     *
     * @param sync Pointer to the shared memory sync block.
     */
    static void notifyAll(ShmSyncBlock* sync) noexcept;

    /**
     * @brief Signals waiting consumers or producers only if `force` is true or waiters are registered.
     */
    static void notifyOneIfWaiting(ShmSyncBlock* sync, bool force = false) noexcept;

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
        const uint32_t seq = prepareWait(sync);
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
    static uint32_t prepareWait(const ShmSyncBlock* sync) noexcept;

    /**
     * @brief Waits for a notification signal starting from a previously captured sequence.
     */
    static bool waitFrom(ShmSyncBlock* sync, uint32_t expectedSeq, Timeout timeout) noexcept;

    /**
     * @brief Waits for a notification signal or until timeout expires.
     *
     * @param sync Pointer to the shared memory sync block.
     * @param timeout Maximum wait duration.
     * @return true if signaled; false if timed out.
     */
    static bool wait(ShmSyncBlock* sync, Timeout timeout) noexcept;
};

} // namespace Proxy::Backend::Shm
