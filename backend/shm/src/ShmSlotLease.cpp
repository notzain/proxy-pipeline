#include "backend/shm/ShmSlotLease.hpp"
#include "backend/shm/ShmRingBuffer.hpp"
#include "backend/shm/sync/ShmSignaler.hpp"
#include <atomic>

namespace Proxy::Backend::Shm {

void ShmSlotLease::settle(void* context, ::Backend::Settlement /*outcome*/) noexcept
{
    auto* lease = static_cast<ShmSlotLease*>(context);
    if (!lease || !lease->slot) {
        return;
    }
    lease->slot->sequence.store(lease->releaseSequence, std::memory_order_release);
    if (lease->notifyNotFull && lease->ring && lease->ring->isValid()) {
        ShmSignaler::notifyOne(lease->ring->notFullSync());
    }
}

} // namespace Proxy::Backend::Shm
