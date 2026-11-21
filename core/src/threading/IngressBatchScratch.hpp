#pragma once

#include "backend/channel/IInputChannel.hpp"
#include "backend/memory/BufferSlot.hpp"
#include "common/compat/Span.hpp"
#include "common/memory/BufferPool.hpp"
#include "common/memory/MutableByteView.hpp"
#include <array>
#include <cstddef>
#include <memory>

namespace Core::Threading::Detail {

/**
 * @brief Reusable batch ingress scratch manager that adapts to a channel's memory model.
 *
 * - For channels where `providesOwnMemory() == true` (e.g. `VendorInputChannel`, `ShmInputChannel`):
 *   calls `slot.prepareForLease()` with zero scratch memory allocated.
 * - For synchronous strategies (`SequentialStrategy`, `DedicatedThreadStrategy`, `SimpleExecutionStrategy`):
 *   lazily allocates a contiguous per-thread scratch array on first poll of a normal channel, keeping
 *   buffers L2/L3-hot with zero atomic operations (`slot.bindScratch(...)`).
 * - For asynchronous worker handoff (`ThreadPoolStrategy` strict-FIFO and MPMC shared queue):
 *   binds a `BufferSlice` acquired from `IBackend::bufferPool()` directly into each `BufferSlot`
 *   (`slot.bindSlice(...)`) so the kernel (`recvmmsg` / `read`) writes straight into pool memory.
 */
template <std::size_t MaxBatch = 16, std::size_t SlotBytes = 65535>
class IngressBatchScratch {
public:
    using ScratchArray = std::array<std::array<std::byte, SlotBytes>, MaxBatch>;

    /**
     * @brief Prepares slots for synchronous in-place consumption (reuses L2/L3-hot scratch buffers).
     */
    Common::Compat::span<::Backend::BufferSlot> prepareSync(const ::Backend::IInputChannel& channel)
    {
        const bool ownMemory = channel.providesOwnMemory();
        if (!ownMemory && !m_scratch) {
            m_scratch = std::make_unique<ScratchArray>();
        }
        for (std::size_t i = 0; i < MaxBatch; ++i) {
            if (ownMemory) {
                m_slots[i].prepareForLease();
            } else {
                m_slots[i].bindScratch(Common::Memory::MutableByteView((*m_scratch)[i]));
            }
        }
        return Common::Compat::span<::Backend::BufferSlot>(m_slots.data(), MaxBatch);
    }

    /**
     * @brief Prepares slots for zero-copy `BufferSlice` handoff to worker queues.
     *
     * Binds a `BufferSlice` per slot directly from @p pool (when its blockSize >= SlotBytes) so the
     * transport writes straight into the slice owned by `m_slots[i]`.
     */
    Common::Compat::span<::Backend::BufferSlot> preparePooled(
        const ::Backend::IInputChannel& channel,
        const std::shared_ptr<Common::Memory::BufferPool>& pool)
    {
        const bool ownMemory = channel.providesOwnMemory();
        const bool canDirectPool = !ownMemory && pool && pool->blockSize() >= SlotBytes;

        for (std::size_t i = 0; i < MaxBatch; ++i) {
            if (ownMemory) {
                m_slots[i].prepareForLease();
                continue;
            }
            if (canDirectPool) {
                if (auto slice = pool->acquire()) {
                    m_slots[i].bindSlice(std::move(*slice));
                    continue;
                }
            }
            if (!m_scratch) {
                m_scratch = std::make_unique<ScratchArray>();
            }
            m_slots[i].bindScratch(Common::Memory::MutableByteView((*m_scratch)[i]));
        }
        return Common::Compat::span<::Backend::BufferSlot>(m_slots.data(), MaxBatch);
    }

    /**
     * @brief Releases any unused pre-acquired `BufferSlice`s beyond @p receivedCount immediately after `receiveBatch()`.
     */
    void releaseUnusedFrom(std::size_t receivedCount) noexcept
    {
        for (std::size_t i = receivedCount; i < MaxBatch; ++i) {
            m_slots[i].reset();
        }
    }

    [[nodiscard]] ::Backend::BufferSlot& slot(std::size_t i) noexcept
    {
        return m_slots[i];
    }

private:
    std::array<::Backend::BufferSlot, MaxBatch> m_slots { };
    std::unique_ptr<ScratchArray> m_scratch;
};

} // namespace Core::Threading::Detail
