#include "common/memory/BufferPool.hpp"
#include <cassert>

namespace Common::Memory {

BufferPool::BufferPool(std::size_t blockSize, std::size_t blockCount)
    : m_blockSize(blockSize)
    , m_blockCount(blockCount)
    , m_storage(blockSize * blockCount)
    , m_nextFree(blockCount)
    , m_available(blockCount)
{
    if (blockCount > 0) {
        for (std::size_t i = 0; i + 1 < blockCount; ++i) {
            m_nextFree[i].store(static_cast<std::uint32_t>(i + 1), std::memory_order_relaxed);
        }
        m_nextFree[blockCount - 1].store(InvalidIndex, std::memory_order_relaxed);
        m_head.store(packHead(0, 0), std::memory_order_release);
    }
}

BufferPool::~BufferPool() = default;

std::uint32_t BufferPool::popFreeIndex() noexcept
{
    std::uint64_t head = m_head.load(std::memory_order_acquire);
    while (true) {
        const std::uint32_t idx = unpackIndex(head);
        if (idx == InvalidIndex) {
            return InvalidIndex;
        }
        const std::uint32_t next = m_nextFree[idx].load(std::memory_order_relaxed);
        const std::uint64_t desired = packHead(unpackTag(head) + 1U, next);
        if (m_head.compare_exchange_weak(head, desired, std::memory_order_acq_rel, std::memory_order_acquire)) {
            m_available.fetch_sub(1, std::memory_order_relaxed);
            return idx;
        }
    }
}

std::optional<BufferPool::ClaimedBlock> BufferPool::acquireBlock() noexcept
{
    const std::uint32_t idx = popFreeIndex();
    if (idx == InvalidIndex) {
        return std::nullopt;
    }
    std::byte* blockData = m_storage.data() + (static_cast<std::size_t>(idx) * m_blockSize);
    return ClaimedBlock {
        .writable = Common::Compat::span<std::byte>(blockData, m_blockSize),
        .blockIndex = idx
    };
}

std::size_t BufferPool::acquireBlocks(Common::Compat::span<ClaimedBlock> outBlocks) noexcept
{
    const std::size_t limit = outBlocks.size() < m_blockCount ? outBlocks.size() : m_blockCount;
    if (limit == 0) {
        return 0;
    }

    std::uint64_t head = m_head.load(std::memory_order_acquire);
    while (true) {
        std::uint32_t cur = unpackIndex(head);
        if (cur == InvalidIndex) {
            return 0;
        }

        std::size_t count = 0;
        while (count < limit && cur != InvalidIndex) {
            outBlocks[count].blockIndex = cur;
            cur = m_nextFree[cur].load(std::memory_order_relaxed);
            ++count;
        }

        const std::uint64_t desired = packHead(unpackTag(head) + 1U, cur);
        if (m_head.compare_exchange_weak(head, desired, std::memory_order_acq_rel, std::memory_order_acquire)) {
            m_available.fetch_sub(count, std::memory_order_relaxed);
            std::byte* const base = m_storage.data();
            for (std::size_t i = 0; i < count; ++i) {
                std::byte* blockData = base + (static_cast<std::size_t>(outBlocks[i].blockIndex) * m_blockSize);
                outBlocks[i].writable = Common::Compat::span<std::byte>(blockData, m_blockSize);
            }
            return count;
        }
    }
}

void BufferPool::release(std::size_t blockIndex) noexcept
{
    assert(blockIndex < m_blockCount);
    const auto idx = static_cast<std::uint32_t>(blockIndex);

    std::uint64_t head = m_head.load(std::memory_order_relaxed);
    while (true) {
        m_nextFree[idx].store(unpackIndex(head), std::memory_order_relaxed);
        const std::uint64_t desired = packHead(unpackTag(head) + 1U, idx);
        if (m_head.compare_exchange_weak(head, desired, std::memory_order_release, std::memory_order_relaxed)) {
            m_available.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
}

void BufferPool::releaseBatch(Common::Compat::span<const std::uint32_t> blockIndices) noexcept
{
    const std::size_t count = blockIndices.size();
    if (count == 0) {
        return;
    }
    if (count == 1) {
        release(blockIndices[0]);
        return;
    }

    for (std::size_t i = 0; i + 1 < count; ++i) {
        assert(blockIndices[i] < m_blockCount);
        m_nextFree[blockIndices[i]].store(blockIndices[i + 1], std::memory_order_relaxed);
    }
    const std::uint32_t first = blockIndices[0];
    const std::uint32_t last = blockIndices[count - 1];
    assert(last < m_blockCount);

    std::uint64_t head = m_head.load(std::memory_order_relaxed);
    while (true) {
        m_nextFree[last].store(unpackIndex(head), std::memory_order_relaxed);
        const std::uint64_t desired = packHead(unpackTag(head) + 1U, first);
        if (m_head.compare_exchange_weak(head, desired, std::memory_order_release, std::memory_order_relaxed)) {
            m_available.fetch_add(count, std::memory_order_relaxed);
            return;
        }
    }
}

std::size_t BufferPool::blockSize() const noexcept
{
    return m_blockSize;
}

std::size_t BufferPool::blockCount() const noexcept
{
    return m_blockCount;
}

std::size_t BufferPool::available() const noexcept
{
    return m_available.load(std::memory_order_relaxed);
}

} // namespace Common::Memory
