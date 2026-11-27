#include "backend/shm/ShmOutputChannel.hpp"
#include "backend/message/EnvelopeHeader.hpp"
#include "backend/message/MessageView.hpp"
#include "backend/shm/ShmRingBuffer.hpp"
#include "common/diagnostics/RateLimitedLogging.hpp"
#include "log/Log.hpp"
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

ShmOutputChannel::ShmOutputChannel(std::string name, std::string destPath, std::size_t capacity)
    : ::Backend::IOutputChannel(std::move(name))
    , m_destPath(std::move(destPath))
    , m_ring(std::make_unique<ShmRingBuffer>(m_destPath, capacity))
    , m_flowController(std::make_unique<Common::Net::FlowController>(capacity))
{
}

ShmOutputChannel::~ShmOutputChannel() = default;

bool ShmOutputChannel::isValid() const noexcept
{
    return m_ring && m_ring->isValid();
}

::Backend::ChannelSendStatus ShmOutputChannel::sendSpanWithStatus(
    Common::Compat::span<const std::byte> message,
    ::Backend::PayloadFormat format)
{
    if (!isValid()) {
        return ::Backend::ChannelSendStatus::FatalError;
    }

    auto tryFinish = [&](bool wasEmpty) -> ::Backend::ChannelSendStatus {
        if (wasEmpty) {
            ShmSignaler::notifyOne(m_ring->notEmptySync());
        }
        if (m_flowController) {
            bool throttled = m_flowController->update(m_ring->size());
            notifyBackpressure(throttled);
            if (throttled) {
                return ::Backend::ChannelSendStatus::HighWatermarkReached;
            }
        }
        return ::Backend::ChannelSendStatus::Success;
    };

    bool wasEmpty = false;
    if (m_ring->push(message, &wasEmpty, format)) {
        return tryFinish(wasEmpty);
    }

    // Adaptive backpressure retry loop
    auto start = std::chrono::steady_clock::now();
    constexpr auto timeout = std::chrono::seconds(2);

    for (int retry = 0; (std::chrono::steady_clock::now() - start) < timeout; ++retry) {
        if (retry < 64) {
            cpuPause();
        } else if (retry < 256) {
            std::this_thread::yield();
        } else {
            ShmSignaler::wait(m_ring->notFullSync(), std::chrono::milliseconds(2));
        }

        if (m_ring->push(message, &wasEmpty, format)) {
            return tryFinish(wasEmpty);
        }
    }

    const auto count = m_backpressureTimeoutCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (Common::Diagnostics::shouldLogEventCount(count)) {
        PROXY_LOG_WARN("Backpressure timeout on channel '{channel}'",
            name(), count);
    }
    return ::Backend::ChannelSendStatus::QueueFull;
}

::Backend::ChannelSendStatus ShmOutputChannel::sendWithStatus(Common::Compat::span<const std::byte> message)
{
    return sendSpanWithStatus(message, ::Backend::PayloadFormat::Enveloped);
}

::Backend::ChannelSendStatus ShmOutputChannel::sendWithStatus(const ::Backend::MessageView& message)
{
    if (message.isEnveloped()) {
        return sendWithStatus(message.rawBuffer());
    }

    const std::size_t envelopeBytes = sizeof(::Backend::EnvelopeHeader) + message.metadata().size() + message.payload().size();
    if (envelopeBytes <= ::Backend::MaxEnvelopeFrameBytes) {
        return ::Backend::IOutputChannel::sendWithStatus(message);
    }

    return sendSpanWithStatus(message.payload(), ::Backend::PayloadFormat::Raw);
}

bool ShmOutputChannel::send(const ::Backend::MessageView& message)
{
    return ::Backend::isAccepted(sendWithStatus(message));
}

bool ShmOutputChannel::send(Common::Compat::span<const std::byte> message)
{
    return ::Backend::isAccepted(sendWithStatus(message));
}

std::size_t ShmOutputChannel::sendBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages)
{
    if (!isValid() || messages.empty()) {
        return 0;
    }

    bool wasEmpty = false;
    std::size_t total = m_ring->pushBatch(messages, &wasEmpty);
    if (wasEmpty && total > 0) {
        ShmSignaler::notifyOne(m_ring->notEmptySync());
    }
    if (total == messages.size()) {
        return total;
    }

    auto start = std::chrono::steady_clock::now();
    constexpr auto timeout = std::chrono::seconds(2);

    // If partial write due to ring capacity, retry with adaptive backpressure until deadline
    for (int retry = 0; total < messages.size() && (std::chrono::steady_clock::now() - start) < timeout; ++retry) {
        if (retry < 64) {
            cpuPause();
        } else if (retry < 256) {
            std::this_thread::yield();
        } else {
            ShmSignaler::wait(m_ring->notFullSync(), std::chrono::milliseconds(2));
        }
        bool chunkWasEmpty = false;
        std::size_t chunk = m_ring->pushBatch(messages.subspan(total), &chunkWasEmpty);
        if (chunkWasEmpty && chunk > 0) {
            ShmSignaler::notifyOne(m_ring->notEmptySync());
        }
        total += chunk;
    }

    if (total < messages.size()) {
        const auto count = m_backpressureTimeoutCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (Common::Diagnostics::shouldLogEventCount(count)) {
            PROXY_LOG_WARN("Backpressure timeout on channel '{channel}'",
                name(), total, messages.size(), count);
        }
    }
    return total;
}

} // namespace Proxy::Backend::Shm
