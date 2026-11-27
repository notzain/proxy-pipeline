#pragma once

#include "backend/memory/Settlement.hpp"
#include <cstdint>

namespace Proxy::Backend::Shm {

class ShmRingBuffer;
class ShmSlabAllocator;
struct ShmSlot;

/**
 * @brief Settlement context that keeps a zero-copy shared-memory message alive until processed.
 *
 * `ShmRingBuffer::popFrame()` populates an `IngressFrame` pointing directly into shared
 * memory (`ShmSlot::payload` or a `ShmSlabAllocator` block) with zero copying. To prevent
 * producers from overwriting those bytes while a handler is still reading them, the slot
 * remains locked until the handler settles the frame (`ack()`, `reject()`, or destruction).
 *
 * On settlement, `settle()`:
 * 1. Returns any attached out-of-band slab block (`slabIndex != InvalidSlabIndex`) to `ShmSlabAllocator`.
 * 2. Advances `ShmSlot::sequence` to `releaseSequence` (`pos + capacity`) so producers can reuse the slot.
 * 3. Signals `notFullSync` to wake a waiting producer if the ring was full when the slot was claimed.
 */
struct ShmSlotLease {
    static constexpr std::uint32_t InvalidSlabIndex = 0xFFFFFFFFU;

    ShmRingBuffer* ring { nullptr };
    ShmSlabAllocator* slab { nullptr };
    ShmSlot* slot { nullptr };
    std::uint64_t releaseSequence { 0 };
    std::uint32_t slabIndex { InvalidSlabIndex };
    bool notifyNotFull { false };

    /**
     * @brief Settlement callback invoked by `Backend::Lease` when the message lease is settled or destroyed.
     */
    static void settle(void* context, ::Backend::Settlement outcome) noexcept;
};

} // namespace Proxy::Backend::Shm
