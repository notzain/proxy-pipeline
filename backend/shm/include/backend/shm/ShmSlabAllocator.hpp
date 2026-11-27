#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace Proxy::Backend::Shm {

/**
 * @brief Lock-free shared-memory fixed-block slab allocator for oversized payloads.
 *
 * `ShmRingBuffer` keeps its ring slots at 2048 bytes so normal packets stay fast and
 * cache-friendly. When a larger message arrives (up to ~64 KB), `ShmRingBuffer` borrows
 * a block from this out-of-band pool, writes the payload there, and stores only the
 * 4-byte block index inside `ShmSlot`.
 *
 * Free blocks are tracked as a lock-free linked stack (often called a Treiber stack)
 * stored directly inside shared memory:
 * - `head` holds the index of the first available block (or `InvalidIndex` if empty).
 * - `nextLinks[i]` holds the index of the next free block after block `i`, just like
 *   a singly-linked list—using array indices instead of raw pointers because `mmap`
 *   may map the file at different virtual addresses in different processes.
 * - `acquire()` pops the top block by atomically swapping `head` to `nextLinks[head]`.
 * - `release(i)` pushes block `i` back onto the top by setting `nextLinks[i] = head`
 *   and atomically swapping `head` to `i`.
 *
 * Because `head` is a 64-bit atomic, the upper 32 bits store a monotonically increasing
 * counter (version tag) and the lower 32 bits store the block index. Incrementing the
 * counter on every pop/push ensures a slow thread cannot be fooled by a block being
 * popped, reused, and pushed back to the same index while it was paused (the ABA problem).
 */
class ShmSlabAllocator {
public:
    static constexpr std::uint32_t InvalidIndex = 0xFFFFFFFFU;

    ShmSlabAllocator() = default;

    /**
     * @brief Binds the allocator to an already-mapped shared-memory region.
     *
     * @param head Pointer to the 64-bit atomic Treiber stack head in shared memory.
     * @param nextLinks Pointer to the array of `capacity` atomic next-free indices.
     * @param storage Base pointer to the contiguous block storage (`capacity * blockSize` bytes).
     * @param capacity Number of slab blocks.
     * @param blockSize Size of each slab block in bytes.
     */
    void attach(
        std::atomic<std::uint64_t>* head,
        std::atomic<std::uint32_t>* nextLinks,
        std::byte* storage,
        std::size_t capacity,
        std::size_t blockSize) noexcept;

    /**
     * @brief Detaches from the mapped region without modifying shared memory.
     */
    void detach() noexcept;

    /**
     * @brief Initializes the free-list links so all `capacity` blocks are available.
     */
    void reset() noexcept;

    /**
     * @brief Pops a free block index from the lock-free slab, or returns `InvalidIndex` if empty.
     */
    [[nodiscard]] std::uint32_t acquire() noexcept;

    /**
     * @brief Returns a previously acquired block index back to the free-list.
     */
    void release(std::uint32_t index) noexcept;

    /**
     * @brief Returns a writable pointer to the start of block @p index, or nullptr if invalid.
     */
    [[nodiscard]] std::byte* blockData(std::uint32_t index) noexcept;

    /**
     * @brief Returns a read-only pointer to the start of block @p index, or nullptr if invalid.
     */
    [[nodiscard]] const std::byte* blockData(std::uint32_t index) const noexcept;

    [[nodiscard]] bool isValid() const noexcept;
    [[nodiscard]] std::size_t capacity() const noexcept { return m_capacity; }
    [[nodiscard]] std::size_t blockSize() const noexcept { return m_blockSize; }

private:
    [[nodiscard]] static constexpr std::uint64_t packHead(std::uint32_t tag, std::uint32_t index) noexcept
    {
        return (static_cast<std::uint64_t>(tag) << 32U) | static_cast<std::uint64_t>(index);
    }

    [[nodiscard]] static constexpr std::uint32_t unpackTag(std::uint64_t head) noexcept
    {
        return static_cast<std::uint32_t>(head >> 32U);
    }

    [[nodiscard]] static constexpr std::uint32_t unpackIndex(std::uint64_t head) noexcept
    {
        return static_cast<std::uint32_t>(head & 0xFFFFFFFFULL);
    }

    std::atomic<std::uint64_t>* m_head { nullptr };
    std::atomic<std::uint32_t>* m_nextLinks { nullptr };
    std::byte* m_storage { nullptr };
    std::size_t m_capacity { 0 };
    std::size_t m_blockSize { 0 };
};

} // namespace Proxy::Backend::Shm
