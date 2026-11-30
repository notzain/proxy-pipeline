#pragma once

#include "common/compat/Span.hpp"
#include "common/memory/SmallSpanBuffer.hpp"
#include "common/queue/ConcurrentQueue.hpp"
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <vector>

namespace Proxy::Backend::InProc {

/**
 * @brief Lock-free in-memory message queue supporting batch pushing and draining,
 *        backed directly by `Common::Queue::ConcurrentQueue`.
 */
class InProcRing {
public:
    static constexpr std::size_t DefaultCapacity = 16384;

    using QueueType = Common::Queue::ConcurrentQueue<std::vector<std::byte>>;

    InProcRing();
    ~InProcRing();

    bool push(Common::Compat::span<const std::byte> message);
    std::size_t pushBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages);

    template <typename ConsumerFn>
    std::size_t drain(std::size_t maxCount, ConsumerFn&& consumer)
    {
        if (maxCount == 0) {
            return 0;
        }
        Common::Memory::SmallSpanBuffer<std::vector<std::byte>, 64> batch(maxCount);
        const std::size_t popped = m_queue.try_dequeue_bulk(m_consumerToken, batch.data(), maxCount);
        if (popped > 0) {
            consumer(Common::Compat::span<const std::vector<std::byte>>(batch.data(), popped));
        }
        return popped;
    }

    void stop() noexcept;

    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] bool empty() const noexcept;

private:
    QueueType m_queue;
    Common::Queue::ConsumerToken m_consumerToken;
    std::atomic<bool> m_stopped { false };
};

} // namespace Proxy::Backend::InProc
