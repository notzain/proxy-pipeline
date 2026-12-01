#pragma once

#include "backend/message/IngressFrame.hpp"
#include "backend/message/PayloadFormat.hpp"
#include "common/compat/Span.hpp"
#include "common/memory/BufferPool.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

namespace Backend {

/**
 * @brief Persistent per-channel window of pre-claimed `BufferPool` blocks.
 *
 * Eliminates wasted atomic `BufferPool` pop/push churn on partial batches and timeouts:
 * - Before a kernel read (`receive` / `recvmmsg`), only the slots consumed by the previous call are refilled.
 * - Unfilled blocks remain staged in the window across calls (0 atomic operations on timeout,
 *   and only `K` atomic acquires when `K` packets arrive).
 * - Because each `IInputChannel` is polled by at most one thread, `StagedPoolWindow` requires zero locks.
 *   When a block is emitted into an `IngressFrame` via `assignFrame()`, `PooledFrameBacking` returns
 *   the block directly to the thread-safe lock-free `BufferPool` upon settlement or destruction.
 */
template <std::size_t MaxBatch = 64>
class StagedPoolWindow {
public:
    struct StagedSlot {
        Common::Compat::span<std::byte> writable { };
        Common::Memory::BufferPool* pool { nullptr };
        std::uint32_t blockIndex { 0 };
    };

    explicit StagedPoolWindow(
        std::shared_ptr<Common::Memory::BufferPool> pool = nullptr,
        std::size_t blockSize = Common::Memory::BufferPool::DefaultBlockSize,
        std::size_t blockCount = Common::Memory::BufferPool::DefaultBlockCount)
        : m_pool(pool ? std::move(pool) : std::make_shared<Common::Memory::BufferPool>(blockSize, blockCount))
    {
    }

    ~StagedPoolWindow() noexcept
    {
        for (std::size_t i = 0; i < m_stagedCount; ++i) {
            if (m_slots[i].pool != nullptr) {
                m_slots[i].pool->release(m_slots[i].blockIndex);
                m_slots[i].pool = nullptr;
            }
        }
    }

    StagedPoolWindow(const StagedPoolWindow&) = delete;
    StagedPoolWindow& operator=(const StagedPoolWindow&) = delete;

    StagedPoolWindow(StagedPoolWindow&& other) noexcept
        : m_pool(std::move(other.m_pool))
        , m_slots(other.m_slots)
        , m_stagedCount(std::exchange(other.m_stagedCount, 0))
    {
        for (std::size_t i = 0; i < m_stagedCount; ++i) {
            other.m_slots[i].pool = nullptr;
            other.m_slots[i].writable = { };
        }
    }

    StagedPoolWindow& operator=(StagedPoolWindow&& other) noexcept
    {
        if (this != &other) {
            for (std::size_t i = 0; i < m_stagedCount; ++i) {
                if (m_slots[i].pool != nullptr) {
                    m_slots[i].pool->release(m_slots[i].blockIndex);
                    m_slots[i].pool = nullptr;
                }
            }
            m_pool = std::move(other.m_pool);
            m_slots = other.m_slots;
            m_stagedCount = std::exchange(other.m_stagedCount, 0);
            for (std::size_t i = 0; i < m_stagedCount; ++i) {
                other.m_slots[i].pool = nullptr;
                other.m_slots[i].writable = { };
            }
        }
        return *this;
    }

    /**
     * @brief Ensures at least @p targetCount (clamped to `MaxBatch`) blocks are staged and ready for writing.
     *
     * @return Number of contiguous staged blocks available at `[0 .. availableCount)`.
     */
    [[nodiscard]] std::size_t prepare(std::size_t targetCount) noexcept
    {
        const std::size_t limit = targetCount < MaxBatch ? targetCount : MaxBatch;
        if (m_stagedCount >= limit) {
            return m_stagedCount;
        }
        const std::size_t needed = limit - m_stagedCount;
        std::array<Common::Memory::BufferPool::ClaimedBlock, MaxBatch> claimed { };
        const std::size_t acquired = m_pool->acquireBlocks(
            Common::Compat::span<Common::Memory::BufferPool::ClaimedBlock>(claimed.data(), needed));
        for (std::size_t i = 0; i < acquired; ++i) {
            m_slots[m_stagedCount++] = StagedSlot {
                .writable = claimed[i].writable,
                .pool = m_pool.get(),
                .blockIndex = claimed[i].blockIndex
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
     * @brief Transfers ownership of staged slot @p idx (populated with @p byteLength bytes)
     *        into @p frame as a `PooledFrameBacking`.
     */
    void assignFrame(
        std::size_t idx,
        IngressFrame& frame,
        std::size_t byteLength,
        PayloadFormat format = PayloadFormat::Enveloped) noexcept
    {
        auto& slot = m_slots[idx];
        auto* ownerPool = std::exchange(slot.pool, nullptr);
        const auto span = slot.writable.subspan(0, byteLength);
        slot.writable = { };
        if (ownerPool != nullptr) {
            frame.assign(span, *ownerPool, slot.blockIndex, format);
        } else {
            frame.reset();
        }
    }

    /**
     * @brief Consumes the first @p count staged slots (after their blocks have been moved into `IngressFrame`s)
     *        and compacts any remaining unused staged slots to the front of the window for the next poll.
     */
    void consumeFirst(std::size_t count) noexcept
    {
        if (count == 0) {
            return;
        }
        if (count >= m_stagedCount) {
            for (std::size_t i = 0; i < m_stagedCount; ++i) {
                if (m_slots[i].pool != nullptr) {
                    m_slots[i].pool->release(m_slots[i].blockIndex);
                    m_slots[i].pool = nullptr;
                }
                m_slots[i].writable = { };
            }
            m_stagedCount = 0;
            return;
        }
        const std::size_t remaining = m_stagedCount - count;
        for (std::size_t i = 0; i < remaining; ++i) {
            m_slots[i] = m_slots[i + count];
        }
        for (std::size_t i = remaining; i < m_stagedCount; ++i) {
            m_slots[i].writable = { };
            m_slots[i].pool = nullptr;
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
    std::shared_ptr<Common::Memory::BufferPool> m_pool;
    std::array<StagedSlot, MaxBatch> m_slots { };
    std::size_t m_stagedCount { 0 };
};

} // namespace Backend
