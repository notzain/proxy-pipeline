#pragma once

#include "backend/memory/Lease.hpp"
#include "common/compat/Span.hpp"
#include "common/memory/BufferPool.hpp"
#include <array>
#include <cstddef>
#include <memory>

namespace Backend {

/**
 * @brief Persistent per-channel window of pre-claimed `BufferPool` blocks.
 *
 * Eliminates wasted atomic `BufferPool` pop/push churn on partial batches and timeouts:
 * - Before a kernel read (`receive` / `recvmmsg`), only the slots consumed by the previous call are refilled.
 * - Unfilled blocks remain staged in the window across calls (0 atomic operations on timeout,
 *   and only `K` atomic acquires when `K` packets arrive).
 * - Because each `IInputChannel` is polled by at most one thread, `StagedPoolWindow` requires zero locks.
 *   When a block is emitted into an `IngressFrame`, its `Lease` returns the block directly to the
 *   thread-safe lock-free `BufferPool` upon settlement by any worker thread.
 */
template <std::size_t MaxBatch = 64>
class StagedPoolWindow {
public:
    struct StagedSlot {
        Common::Compat::span<std::byte> writable { };
        Lease lease { };
    };

    explicit StagedPoolWindow(
        std::shared_ptr<Common::Memory::BufferPool> pool = nullptr,
        std::size_t blockSize = Common::Memory::BufferPool::DefaultBlockSize,
        std::size_t blockCount = Common::Memory::BufferPool::DefaultBlockCount)
        : m_pool(pool ? std::move(pool) : std::make_shared<Common::Memory::BufferPool>(blockSize, blockCount))
    {
    }

    /**
     * @brief Ensures at least @p targetCount (clamped to `MaxBatch`) blocks are staged and ready for writing.
     *
     * @return Number of contiguous staged blocks available at `[0 .. availableCount)`.
     */
    [[nodiscard]] std::size_t prepare(std::size_t targetCount) noexcept
    {
        const std::size_t limit = targetCount < MaxBatch ? targetCount : MaxBatch;
        while (m_stagedCount < limit) {
            auto claimed = m_pool->acquireBlock();
            if (!claimed) {
                break;
            }
            m_slots[m_stagedCount++] = StagedSlot {
                .writable = claimed->writable,
                .lease = Lease(SettlementToken(claimed->leaseContext, &StagedPoolWindow::settleBlock))
            };
        }
        return m_stagedCount;
    }

    /**
     * @brief Accesses the i-th staged slot (`0 <= i < stagedCount()`).
     */
    [[nodiscard]] StagedSlot& operator[](std::size_t i) noexcept
    {
        return m_slots[i];
    }

    /**
     * @brief Consumes the first @p count staged slots (after their `lease`s have been moved into `IngressFrame`s)
     *        and compacts any remaining unused staged slots to the front of the window for the next poll.
     */
    void consumeFirst(std::size_t count) noexcept
    {
        if (count == 0) {
            return;
        }
        if (count >= m_stagedCount) {
            for (std::size_t i = 0; i < m_stagedCount; ++i) {
                m_slots[i].writable = { };
                m_slots[i].lease.release();
            }
            m_stagedCount = 0;
            return;
        }
        const std::size_t remaining = m_stagedCount - count;
        for (std::size_t i = 0; i < remaining; ++i) {
            m_slots[i] = std::move(m_slots[i + count]);
        }
        for (std::size_t i = remaining; i < m_stagedCount; ++i) {
            m_slots[i].writable = { };
        }
        m_stagedCount = remaining;
    }

    [[nodiscard]] std::size_t stagedCount() const noexcept
    {
        return m_stagedCount;
    }

    [[nodiscard]] const std::shared_ptr<Common::Memory::BufferPool>& pool() const noexcept
    {
        return m_pool;
    }

private:
    static void settleBlock(void* context, Settlement /*outcome*/) noexcept
    {
        Common::Memory::BufferPool::BlockLease::recycle(context);
    }

    std::shared_ptr<Common::Memory::BufferPool> m_pool;
    std::array<StagedSlot, MaxBatch> m_slots { };
    std::size_t m_stagedCount { 0 };
};

} // namespace Backend
