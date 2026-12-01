#pragma once

#include "ShmMapping.hpp"
#include "ShmPeerLock.hpp"
#include "backend/shm/ShmRingBuffer.hpp"
#include "backend/shm/ShmSlabAllocator.hpp"
#include "backend/shm/ShmSlotLease.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

namespace Proxy::Backend::Shm {

/**
 * @brief Shared lifetime anchor for a mapped SHM ring, its slab allocator, and pre-allocated slot leases.
 *
 * Owned via `std::shared_ptr<ShmRingState>` by `ShmRingBuffer` and temporarily retained by active
 * `ShmSlotLease` instances so moving or destroying a `ShmRingBuffer` while `IngressFrame`s are
 * in-flight never leaves dangling pointers into unmapped memory.
 */
struct ShmRingState {
    ShmMapping mapping;
    ShmPeerLock peerLock;
    ShmHeader* header { nullptr };
    ShmSlot* slots { nullptr };
    ShmSlabAllocator slab;
    std::size_t capacity { 0 };
    std::vector<ShmSlotLease> slotLeases;
    std::deque<std::uint64_t> recoveryPositions;
    mutable std::mutex recoveryMutex;
    std::atomic<bool> hasPendingRecovery { false };
    std::atomic<bool> corrupted { false };
    std::atomic<std::uint64_t> invalidSlotCount { 0 };
    std::atomic<std::uint64_t> abandonedSlotCount { 0 };

    [[nodiscard]] bool isValid() const noexcept
    {
        return mapping.isValid() && header != nullptr && slots != nullptr
            && slab.isValid() && capacity != 0 && !corrupted.load(std::memory_order_relaxed);
    }

    void releaseSlot(ShmSlot& slot, std::uint64_t releaseSequence) noexcept
    {
        slot.sequence.store(releaseSequence, std::memory_order_release);
        if (header != nullptr) {
            ShmSignaler::notifyOneIfWaiting(&header->notFullSync);
        }
    }
};

} // namespace Proxy::Backend::Shm
