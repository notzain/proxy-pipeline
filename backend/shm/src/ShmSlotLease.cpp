#include "backend/shm/ShmSlotLease.hpp"
#include "backend/shm/ShmRingBuffer.hpp"
#include "backend/shm/ShmSlabAllocator.hpp"

namespace Proxy::Backend::Shm {

void ShmSlotLease::settle(void* context, ::Backend::Settlement /*outcome*/) noexcept
{
    auto* lease = static_cast<ShmSlotLease*>(context);
    if (!lease || !lease->ring || !lease->slot) {
        return;
    }
    if (lease->slab && lease->slabIndex != InvalidSlabIndex) {
        lease->slab->release(lease->slabIndex);
        lease->slabIndex = InvalidSlabIndex;
    }
    lease->ring->releaseSlot(*lease->slot, lease->releaseSequence, lease->notifyNotFull);
}

} // namespace Proxy::Backend::Shm
