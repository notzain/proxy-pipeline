#include "backend/shm/ShmSlotLease.hpp"
#include "ShmRingState.hpp"

namespace Proxy::Backend::Shm {

void ShmSlotLease::settle(void* context, ::Backend::Settlement /*outcome*/) noexcept
{
    auto* lease = static_cast<ShmSlotLease*>(context);
    if (!lease || !lease->slot) {
        return;
    }
    // Move owner onto the stack first: releasing the slot may allow ShmRingState
    // (which owns this ShmSlotLease array) to be destroyed once we return.
    auto keepAlive = std::move(lease->owner);
    if (!keepAlive) {
        return;
    }
    const std::uint32_t slabIdx = lease->slabIndex;
    const std::uint64_t releaseSeq = lease->releaseSequence;
    ShmSlot* slot = lease->slot;
    lease->slabIndex = InvalidSlabIndex;

    if (slabIdx != InvalidSlabIndex) {
        keepAlive->slab.release(slabIdx);
    }
    keepAlive->releaseSlot(*slot, releaseSeq);
}

} // namespace Proxy::Backend::Shm
