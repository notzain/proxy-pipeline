#include "backend/shm/ShmSlabAllocator.hpp"

namespace Proxy::Backend::Shm {

void ShmSlabAllocator::attach(
    std::atomic<std::uint64_t>* head,
    std::atomic<std::uint32_t>* nextLinks,
    std::byte* storage,
    std::size_t capacity,
    std::size_t blockSize) noexcept
{
    m_head = head;
    m_nextLinks = nextLinks;
    m_storage = storage;
    m_capacity = capacity;
    m_blockSize = blockSize;
}

void ShmSlabAllocator::detach() noexcept
{
    m_head = nullptr;
    m_nextLinks = nullptr;
    m_storage = nullptr;
    m_capacity = 0;
    m_blockSize = 0;
}

bool ShmSlabAllocator::isValid() const noexcept
{
    return m_head != nullptr && m_nextLinks != nullptr && m_storage != nullptr
        && m_capacity > 0 && m_blockSize > 0;
}

void ShmSlabAllocator::reset() noexcept
{
    if (!m_head || !m_nextLinks) {
        return;
    }
    for (std::size_t i = 0; i + 1 < m_capacity; ++i) {
        m_nextLinks[i].store(static_cast<std::uint32_t>(i + 1), std::memory_order_relaxed);
    }
    if (m_capacity > 0) {
        m_nextLinks[m_capacity - 1].store(InvalidIndex, std::memory_order_relaxed);
        m_head->store(packHead(0, 0), std::memory_order_release);
    } else {
        m_head->store(packHead(0, InvalidIndex), std::memory_order_release);
    }
}

std::uint32_t ShmSlabAllocator::acquire() noexcept
{
    if (!isValid()) {
        return InvalidIndex;
    }
    // Pop the top free block from the stack without a mutex:
    // 1. Read the current top index (`idx`) and its version counter (`tag`).
    // 2. Look up `nextLinks[idx]` (the block that will become the new top).
    // 3. Atomically swap `head` from `(tag, idx)` to `(tag + 1, next)`.
    // If another thread/process modified `head` in the meantime, CAS fails and we retry.
    // Incrementing `tag` prevents the ABA race where `idx` is popped and pushed back
    // before step 3, which would otherwise make a stale `next` look valid.
    std::uint64_t head = m_head->load(std::memory_order_acquire);
    while (true) {
        const std::uint32_t idx = unpackIndex(head);
        if (idx == InvalidIndex || idx >= m_capacity) {
            return InvalidIndex;
        }
        const std::uint32_t next = m_nextLinks[idx].load(std::memory_order_relaxed);
        const std::uint64_t newHead = packHead(unpackTag(head) + 1U, next);
        if (m_head->compare_exchange_weak(
                head, newHead, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return idx;
        }
    }
}

void ShmSlabAllocator::release(std::uint32_t index) noexcept
{
    if (!isValid() || index >= m_capacity) {
        return;
    }
    // Push `index` back onto the top of the free stack without a mutex:
    // 1. Point `nextLinks[index]` to the current top (`headIdx`).
    // 2. Atomically swap `head` from `(tag, headIdx)` to `(tag + 1, index)`.
    // `memory_order_release` ensures prior reads from this block complete before another
    // producer can acquire and overwrite it.
    std::uint64_t head = m_head->load(std::memory_order_acquire);
    while (true) {
        const std::uint32_t headIdx = unpackIndex(head);
        m_nextLinks[index].store(headIdx, std::memory_order_relaxed);
        const std::uint64_t newHead = packHead(unpackTag(head) + 1U, index);
        if (m_head->compare_exchange_weak(
                head, newHead, std::memory_order_release, std::memory_order_acquire)) {
            return;
        }
    }
}

std::byte* ShmSlabAllocator::blockData(std::uint32_t index) noexcept
{
    if (!m_storage || index >= m_capacity) {
        return nullptr;
    }
    return m_storage + static_cast<std::size_t>(index) * m_blockSize;
}

const std::byte* ShmSlabAllocator::blockData(std::uint32_t index) const noexcept
{
    if (!m_storage || index >= m_capacity) {
        return nullptr;
    }
    return m_storage + static_cast<std::size_t>(index) * m_blockSize;
}

} // namespace Proxy::Backend::Shm
