#include "common/memory/BufferPool.hpp"
#include <cassert>

namespace Common::Memory {

void BufferPool::BlockLease::settle(void* context, std::uint8_t /*outcome*/) noexcept
{
    recycle(context);
}

void BufferPool::BlockLease::recycle(void* context) noexcept
{
    auto* lease = static_cast<BlockLease*>(context);
    if (lease && lease->pool) {
        lease->pool->release(lease->index);
    }
}

BufferPool::BufferPool(std::size_t blockSize, std::size_t blockCount)
    : m_blockSize(blockSize)
    , m_blockCount(blockCount)
    , m_storage(blockSize * blockCount)
    , m_blockLeases(blockCount)
    , m_nextFree(blockCount)
    , m_available(blockCount)
{
    for (std::size_t i = 0; i < blockCount; ++i) {
        m_blockLeases[i].pool = this;
        m_blockLeases[i].index = static_cast<std::uint32_t>(i);
    }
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

std::optional<BufferSlice> BufferPool::acquire()
{
    const std::uint32_t idx = popFreeIndex();
    if (idx == InvalidIndex) {
        return std::nullopt;
    }
    std::byte* blockData = m_storage.data() + (static_cast<std::size_t>(idx) * m_blockSize);
    return BufferSlice(blockData, m_blockSize, static_cast<std::size_t>(idx), shared_from_this());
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
        .leaseContext = &m_blockLeases[idx]
    };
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
