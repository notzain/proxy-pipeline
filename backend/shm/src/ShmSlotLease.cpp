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

void ShmSlotLease::settleBatch(void* const* contexts, const ::Backend::Settlement* /*outcomes*/, std::size_t count) noexcept
{
    if (contexts == nullptr || count == 0) {
        return;
    }

    // Track the active ShmRingState so we notify waiting producers at most once per ring per batch,
    // avoiding a full memory_order_seq_cst fence on every individual slot release.
    std::shared_ptr<ShmRingState> activeRing;
    for (std::size_t i = 0; i < count; ++i) {
        auto* lease = static_cast<ShmSlotLease*>(contexts[i]);
        if (!lease || !lease->slot) {
            continue;
        }
        auto keepAlive = std::move(lease->owner);
        if (!keepAlive) {
            continue;
        }

        if (activeRing && activeRing.get() != keepAlive.get()) {
            activeRing->notifyNotFull();
            activeRing.reset();
        }
        if (!activeRing) {
            activeRing = keepAlive;
        }

        const std::uint32_t slabIdx = lease->slabIndex;
        const std::uint64_t releaseSeq = lease->releaseSequence;
        ShmSlot* slot = lease->slot;
        lease->slabIndex = InvalidSlabIndex;

        if (slabIdx != InvalidSlabIndex) {
            keepAlive->slab.release(slabIdx);
        }
        keepAlive->releaseSlotNoNotify(*slot, releaseSeq);
    }

    if (activeRing) {
        activeRing->notifyNotFull();
    }
}

std::string_view ShmSlotLease::describe(const void* context) noexcept
{
    const auto* lease = static_cast<const ShmSlotLease*>(context);
    if (!lease) {
        return "shm";
    }
    return (lease->slabIndex == InvalidSlabIndex) ? "shm:tier1(inline)" : "shm:tier2(slab)";
}

} // namespace Proxy::Backend::Shm
