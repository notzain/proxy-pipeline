#pragma once

#include "common/compat/Span.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace Common::Memory {

/**
 * @brief High-performance lock-free fixed-block memory slab pool.
 *
 * Pre-allocates a contiguous pool of blocks (e.g. 64 KB per block).
 * Acquiring and releasing blocks are lock-free via a 64-bit tagged Treiber free-list
 * (32-bit ABA tag + 32-bit next-index), completely eliminating spinlock contention
 * across concurrent poller and worker threads.
 */
class BufferPool {
public:
    /// 64 KB + 128 B headroom so MaxDatagramBytes (65535) fits alongside the 66 B ingress preamble.
    static constexpr std::size_t DefaultBlockSize = 65664;
    static constexpr std::size_t DefaultBlockCount = 4096;

    /**
     * @brief Raw block claim containing the writable block span and its pool block index.
     */
    struct ClaimedBlock {
        Common::Compat::span<std::byte> writable { };
        std::uint32_t blockIndex { 0 };
    };

    explicit BufferPool(std::size_t blockSize = DefaultBlockSize, std::size_t blockCount = DefaultBlockCount);
    ~BufferPool();

    BufferPool(const BufferPool&) = delete;
    BufferPool& operator=(const BufferPool&) = delete;
    BufferPool(BufferPool&&) = delete;
    BufferPool& operator=(BufferPool&&) = delete;

    /**
     * @brief Acquires a raw block and its pool index (zero shared_ptr refcount overhead).
     */
    [[nodiscard]] std::optional<ClaimedBlock> acquireBlock() noexcept;

    /**
     * @brief Acquires up to `outBlocks.size()` blocks in a single atomic CAS on the free-list head.
     *
     * @return Number of blocks acquired (0 if the pool is empty).
     */
    [[nodiscard]] std::size_t acquireBlocks(Common::Compat::span<ClaimedBlock> outBlocks) noexcept;

    /**
     * @brief Releases a block back to the pool. Called automatically by PooledFrameBacking.
     */
    void release(std::size_t blockIndex) noexcept;

    /**
     * @brief Releases a batch of blocks back to the pool in a single atomic CAS on the free-list head.
     */
    void releaseBatch(Common::Compat::span<const std::uint32_t> blockIndices) noexcept;

    [[nodiscard]] std::size_t blockSize() const noexcept;
    [[nodiscard]] std::size_t blockCount() const noexcept;
    [[nodiscard]] std::size_t available() const noexcept;

private:
    static constexpr std::uint32_t InvalidIndex = 0xFFFFFFFFU;

    [[nodiscard]] std::uint32_t popFreeIndex() noexcept;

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

    std::size_t m_blockSize;
    std::size_t m_blockCount;
    std::vector<std::byte> m_storage;

    // Lock-free tagged Treiber stack of free block indices
    std::vector<std::atomic<std::uint32_t>> m_nextFree;
    alignas(64) std::atomic<std::uint64_t> m_head { packHead(0, InvalidIndex) };
    alignas(64) std::atomic<std::size_t> m_available { 0 };
};

} // namespace Common::Memory
