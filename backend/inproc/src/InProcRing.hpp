#pragma once

#include "backend/message/IngressFrame.hpp"
#include "common/compat/Span.hpp"
#include "common/memory/BufferPool.hpp"
#include "common/queue/ConcurrentQueue.hpp"
#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>

namespace Proxy::Backend::InProc {

/**
 * @brief Lock-free in-memory message ring backed by `Common::Queue::BlockingConcurrentQueue<IngressFrame>`
 *        and a shared `Common::Memory::BufferPool`.
 *
 * Producers copy each message once into a pre-allocated `BufferPool` block and hand the resulting
 * `IngressFrame` directly to consumers via `drain()`—zero steady-state heap allocations and no
 * second copy on receive. Oversized (> blockSize) or burst-overflow payloads fall back cleanly to
 * owned heap buffers via `IngressFrame::assignOwned()`.
 */
class InProcRing {
public:
    static constexpr std::size_t DefaultCapacity = 16384;

    using QueueType = Common::Queue::BlockingConcurrentQueue<::Backend::IngressFrame>;

    explicit InProcRing(std::shared_ptr<Common::Memory::BufferPool> pool = nullptr);
    ~InProcRing();

    bool push(
        Common::Compat::span<const std::byte> message,
        ::Backend::PayloadFormat format = ::Backend::PayloadFormat::Enveloped);
    std::size_t pushBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages);

    /**
     * @brief Dequeues up to `outFrames.size()` ready frames directly into caller-owned slots,
     *        blocking up to @p timeout via the queue's lightweight semaphore when empty.
     */
    std::size_t drain(
        Common::Compat::span<::Backend::IngressFrame> outFrames,
        std::chrono::milliseconds timeout = std::chrono::milliseconds(0));

    void stop() noexcept;

    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] bool empty() const noexcept;

private:
    [[nodiscard]] ::Backend::IngressFrame makeFrame(
        Common::Compat::span<const std::byte> message,
        ::Backend::PayloadFormat format) const;

    // Declared before m_queue so any remaining pooled IngressFrames are destroyed
    // (returning their blocks) while m_pool is still alive.
    std::shared_ptr<Common::Memory::BufferPool> m_pool;
    QueueType m_queue;
    Common::Queue::ConsumerToken m_consumerToken;
    std::atomic<bool> m_stopped { false };
};

} // namespace Proxy::Backend::InProc
