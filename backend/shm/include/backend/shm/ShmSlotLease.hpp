#pragma once

#include "backend/memory/Settlement.hpp"
#include <cstdint>

namespace Proxy::Backend::Shm {

class ShmRingBuffer;
struct ShmSlot;

/**
 * @brief Pre-allocated completion context linking a leased in-flight `ShmSlot` to its `Backend::SettlementToken`.
 *
 * When a consumer receives a zero-copy leased view directly from shared memory (`ShmRingBuffer::popSlot`),
 * the ring slot cannot be recycled for producer overwrites until the handler finishes processing the message.
 * `ShmSlotLease` holds the slot pointer, the target release sequence number (`pos + capacity`), and whether
 * `notFullSync` must be notified upon completion.
 */
struct ShmSlotLease {
    ShmRingBuffer* ring { nullptr };
    ShmSlot* slot { nullptr };
    std::uint64_t releaseSequence { 0 };
    bool notifyNotFull { false };

    /**
     * @brief Settlement callback invoked by `Backend::SettlementToken` when the message lease is settled or destroyed.
     */
    static void settle(void* context, ::Backend::Settlement outcome) noexcept;
};

} // namespace Proxy::Backend::Shm
