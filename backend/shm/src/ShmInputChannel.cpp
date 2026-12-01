#include "backend/shm/ShmInputChannel.hpp"
#include "backend/shm/ShmRingBuffer.hpp"
#include <algorithm>
#include <chrono>
#include <system_error>
#include <thread>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace Proxy::Backend::Shm {

namespace {

    inline void cpuPause() noexcept
    {
#if defined(__x86_64__) || defined(_M_X64)
        _mm_pause();
#elif defined(__aarch64__)
        asm volatile("yield");
#else
        std::this_thread::yield();
#endif
    }

} // namespace

ShmInputChannel::ShmInputChannel(std::string name, std::string path, std::size_t capacity)
    : ::Backend::IInputChannel(std::move(name))
    , m_path(std::move(path))
    , m_ring(std::make_unique<ShmRingBuffer>(m_path, capacity))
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
    if (timeout.count() == 0) {
        return BatchResult::err({ 0, Common::Net::ReceiveTimeout { } });
    }

    auto start = std::chrono::steady_clock::now();
    auto deadline = start + timeout;

    // Adaptive spin for high-speed burst transitions
    for (int spin = 0; spin < 64; ++spin) {
        cpuPause();
        count = tryDequeueBatch();
        if (count > 0) {
            return BatchResult::ok(count);
        }
    }

    // Kernel bypass event signaling wait (futex / pshared cond)
    while (std::chrono::steady_clock::now() < deadline) {
        auto remaining = std::chrono::duration_cast<Timeout>(deadline - std::chrono::steady_clock::now());
        if (remaining.count() <= 0) {
            break;
        }
        auto waitDuration = std::min(remaining, Timeout(10));
        const uint32_t waitSeq = ShmSignaler::prepareWait(m_ring->notEmptySync());
        m_ring->beginNotEmptyWait();
        count = tryDequeueBatch();
        if (count > 0) {
            m_ring->endNotEmptyWait();
            return BatchResult::ok(count);
        }
        ShmSignaler::waitFrom(m_ring->notEmptySync(), waitSeq, waitDuration);
        m_ring->endNotEmptyWait();

        count = tryDequeueBatch();
        if (count > 0) {
            return BatchResult::ok(count);
        }
    }

    return BatchResult::err({ 0, Common::Net::ReceiveTimeout { } });
}

} // namespace Proxy::Backend::Shm
