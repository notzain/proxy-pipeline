#pragma once

#include "backend/memory/Settlement.hpp"
#include <cstdint>
#include <memory>
#include <string_view>

namespace Proxy::Backend::Shm {

struct ShmRingState;
struct ShmSlot;

/**
 * @brief Settlement context that keeps a zero-copy shared-memory message alive until processed.
 *
 * `ShmRingBuffer` pre-allocates one `ShmSlotLease` per ring slot inside its shared `ShmRingState`
 * (zero per-frame heap allocations). When a slot is popped into an `IngressFrame`, `owner` is
 * populated with a `std::shared_ptr<ShmRingState>` so the underlying `mmap` and slab remain valid
 * even if the `ShmRingBuffer` is moved or destroyed while frames are still in-flight in a thread pool.
 *
 * On settlement, `settle()`:
 * 1. Moves `owner` onto the stack so `ShmRingState` stays alive for the duration of settlement.
 * 2. Returns any attached out-of-band slab block (`slabIndex != InvalidSlabIndex`) to `ShmSlabAllocator`.
 * 3. Advances `ShmSlot::sequence` to `releaseSequence` (`pos + capacity`) and wakes a waiting producer if any.
 */
#if defined(__APPLE__) && defined(__aarch64__)
constexpr std::size_t kShmLeaseCacheLineSize = 128;
#else
constexpr std::size_t kShmLeaseCacheLineSize = 64;
#endif

struct alignas(kShmLeaseCacheLineSize) ShmSlotLease {
    static constexpr std::uint32_t InvalidSlabIndex = 0xFFFFFFFFU;

    std::shared_ptr<ShmRingState> owner;
    ShmSlot* slot { nullptr };
    std::uint64_t releaseSequence { 0 };
    std::uint32_t slabIndex { InvalidSlabIndex };

    /**
     * @brief Settlement callback invoked by `Backend::Lease` when the message lease is settled or destroyed.
     */
    static void settle(void* context, ::Backend::Settlement outcome) noexcept;

    /**
     * @brief Batch settlement callback invoked by `IngressFrame::settleBatch` to release multiple
     *        SHM slots and issue at most one producer wakeup fence per batch.
     */
    static void settleBatch(void* const* contexts, const ::Backend::Settlement* outcomes, std::size_t count) noexcept;

    /**
     * @brief Returns `"shm:tier1(inline)"` or `"shm:tier2(slab)"` depending on `slabIndex`.
     */
    [[nodiscard]] static std::string_view describe(const void* context) noexcept;
};

} // namespace Proxy::Backend::Shm
