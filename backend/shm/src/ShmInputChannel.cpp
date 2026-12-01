#include "backend/shm/ShmInputChannel.hpp"
#include "backend/shm/ShmRingBuffer.hpp"
#include "common/compat/CpuPause.hpp"
#include <chrono>
#include <system_error>

namespace Proxy::Backend::Shm {

ShmInputChannel::ShmInputChannel(std::string name, std::string path, std::size_t capacity)
    : ::Backend::IInputChannel(std::move(name))
    , m_path(std::move(path))
    , m_ring(std::make_unique<ShmRingBuffer>(m_path, capacity, ShmRingRole::Consumer))
{
}

ShmInputChannel::~ShmInputChannel() = default;

bool ShmInputChannel::isValid() const noexcept
{
    return m_ring && m_ring->isValid();
}

void ShmInputChannel::reset()
{
    if (m_ring) {
        m_ring->reset();
    }
}

BatchResult ShmInputChannel::receiveBatch(
    Common::Compat::span<::Backend::IngressFrame> frames,
    Timeout timeout)
{
    if (!isValid() || frames.empty()) {
        return frames.empty()
            ? BatchResult::err({ 0, Common::Net::ReceiveFailure { std::make_error_code(std::errc::invalid_argument) } })
            : BatchResult::err({ 0, Common::Net::ReceiveClosed { } });
    }

    auto tryDequeueBatch = [&]() -> std::size_t {
        return m_ring->popBatch(frames);
    };

    // Fast-path: speculative burst dequeue
    std::size_t count = tryDequeueBatch();
    if (count > 0) {
        return BatchResult::ok(count);
    }
    if (timeout.count() <= 0) {
        return BatchResult::err({ 0, Common::Net::ReceiveTimeout { } });
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout;

    // Short adaptive spin for tight burst transitions before sleeping
    Common::Compat::SpinBackoff backoff(64, 0);
    while (backoff.spinOnce()) {
        count = tryDequeueBatch();
        if (count > 0) {
            return BatchResult::ok(count);
        }
    }

    while (true) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            break;
        }
        const auto remaining = std::chrono::duration_cast<Timeout>(deadline - now);
        if (remaining.count() <= 0) {
            break;
        }
        if (m_ring->waitForReadable(
                [&]() {
                    count = tryDequeueBatch();
                    return count > 0;
                },
                remaining)) {
            return BatchResult::ok(count);
        }
    }

    // Cold path: if the wait timed out while writeIndex > readIndex because a producer
    // crashed mid-write, skip only the abandoned uncommitted slot(s) and drain valid messages.
    while (m_ring->recoverAbandonedWriteSlot()) {
        count = tryDequeueBatch();
        if (count > 0) {
            return BatchResult::ok(count);
        }
    }

    return BatchResult::err({ 0, Common::Net::ReceiveTimeout { } });
}

} // namespace Proxy::Backend::Shm
