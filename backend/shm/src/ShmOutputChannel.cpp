#include "backend/shm/ShmOutputChannel.hpp"
#include "ShmStagedStore.hpp"
#include "backend/message/EnvelopeHeader.hpp"
#include "backend/message/MessageView.hpp"
#include "backend/shm/ShmRingBuffer.hpp"
#include "common/compat/CpuPause.hpp"
#include "common/compat/Time.hpp"
#include "common/diagnostics/RateLimitedLogging.hpp"
#include "common/memory/SmallSpanBuffer.hpp"
#include "log/Log.hpp"
#include <array>
#include <chrono>
#include <limits>

namespace Proxy::Backend::Shm {

namespace {

    constexpr auto BackpressureTimeout = std::chrono::seconds(2);

    template <typename NotifyFn, typename PushFn>
    ::Backend::ChannelSendStatus pushWithBackpressure(
        ShmRingBuffer& ring,
        Common::Net::FlowController* flowController,
        std::string_view channelName,
        std::atomic<std::uint64_t>& timeoutCount,
        NotifyFn&& notifyFn,
        PushFn&& pushFn)
    {
        auto finish = [&]() -> ::Backend::ChannelSendStatus {
            if (flowController) {
                const bool throttled = flowController->update(ring.size());
                notifyFn(throttled);
                if (throttled) {
                    return ::Backend::ChannelSendStatus::HighWatermarkReached;
                }
            }
            return ::Backend::ChannelSendStatus::Success;
        };

        if (pushFn()) {
            return finish();
        }

        const auto deadline = std::chrono::steady_clock::now() + BackpressureTimeout;
        Common::Compat::SpinBackoff backoff(64, 16);

        while (true) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                break;
            }
            if (backoff.spinOnce()) {
                if (pushFn()) {
                    return finish();
                }
                continue;
            }
            const auto remaining = std::chrono::duration_cast<ShmSignaler::Timeout>(deadline - now);
            if (remaining.count() <= 0) {
                break;
            }
            if (ring.waitForWritable(pushFn, remaining)) {
                return finish();
            }
        }

        const auto count = timeoutCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (Common::Diagnostics::shouldLogEventCount(count)) {
            PROXY_LOG_WARN("Backpressure timeout on channel '{channel}'",
                channelName, count);
        }
        return ::Backend::ChannelSendStatus::QueueFull;
    }

} // namespace

ShmOutputChannel::ShmOutputChannel(std::string name, std::string destPath, std::size_t capacity)
    : ::Backend::IOutputChannel(std::move(name))
    , m_destPath(std::move(destPath))
    , m_ring(std::make_unique<ShmRingBuffer>(m_destPath, capacity, ShmRingRole::Producer))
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
    ::Backend::PayloadFormat format,
    std::uint64_t timestampNs)
{
    if (!isValid()) {
        return ::Backend::ChannelSendStatus::FatalError;
    }

    return pushWithBackpressure(
        *m_ring,
        m_flowController.get(),
        name(),
        m_backpressureTimeoutCount,
        [this](bool throttled) { notifyBackpressure(throttled); },
        [&]() { return m_ring->push(message, format, timestampNs); });
}

::Backend::ChannelSendStatus ShmOutputChannel::sendEnvelopedWithStatus(
    const ::Backend::MessageView& message)
{
    if (!isValid()) {
        return ::Backend::ChannelSendStatus::FatalError;
    }

    const auto metadata = message.metadata();
    const auto payload = message.payload();
    if (metadata.size() > std::numeric_limits<std::uint16_t>::max()) {
        return ::Backend::ChannelSendStatus::FatalError;
    }

    std::array<std::byte, sizeof(::Backend::EnvelopeHeader)> hdrBytes { };
    const auto ts = Common::Compat::fromEpochNs(message.timestampNs());
    if (::Backend::writeEnvelopeHeader(
            hdrBytes,
            message.protocol(),
            static_cast<std::uint16_t>(metadata.size()),
            static_cast<std::uint64_t>(payload.size()),
            ts)
        == 0) {
        return ::Backend::ChannelSendStatus::FatalError;
    }
    hdrBytes[2] = static_cast<std::byte>(message.version());

    const std::array<Common::Compat::span<const std::byte>, 3> segments { hdrBytes, metadata, payload };

    return pushWithBackpressure(
        *m_ring,
        m_flowController.get(),
        name(),
        m_backpressureTimeoutCount,
        [this](bool throttled) { notifyBackpressure(throttled); },
        [&]() {
            return m_ring->pushSegments(segments, ::Backend::PayloadFormat::Enveloped, message.timestampNs());
        });
}

::Backend::ChannelSendStatus ShmOutputChannel::sendStagedRefWithStatus(
    std::string_view stagedPath,
    std::size_t payloadSize,
    ::Backend::PayloadFormat format)
{
    if (!isValid()) {
        return ::Backend::ChannelSendStatus::FatalError;
    }

    return pushWithBackpressure(
        *m_ring,
        m_flowController.get(),
        name(),
        m_backpressureTimeoutCount,
        [this](bool throttled) { notifyBackpressure(throttled); },
        [&]() { return m_ring->pushStagedRef(stagedPath, payloadSize, format); });
}

::Backend::ChannelSendStatus ShmOutputChannel::sendWithStatus(Common::Compat::span<const std::byte> message)
{
    return sendSpanWithStatus(message, ::Backend::PayloadFormat::Enveloped);
}

::Backend::ChannelSendStatus ShmOutputChannel::sendWithStatus(const ::Backend::MessageView& message)
{
    if (auto passthrough = ShmStagedStore::tryAcquirePassthrough(message); passthrough.isValid()) {
        const auto status = sendStagedRefWithStatus(
            passthrough.path(),
            passthrough.mappedSize(),
            passthrough.format());
        if (::Backend::isAccepted(status)) {
            passthrough.commit();
        }
        return status;
    }

    if (message.isEnveloped()) {
        return sendWithStatus(message.rawBuffer());
    }

    return sendEnvelopedWithStatus(message);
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

    std::size_t total = m_ring->pushBatch(messages);
    if (total == messages.size()) {
        return total;
    }

    const auto deadline = std::chrono::steady_clock::now() + BackpressureTimeout;
    Common::Compat::SpinBackoff backoff(64, 192);

    auto pushNextChunk = [&]() -> bool {
        total += m_ring->pushBatch(messages.subspan(total));
        return total == messages.size();
    };

    while (total < messages.size()) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            break;
        }
        if (backoff.spinOnce()) {
            if (pushNextChunk()) {
                break;
            }
            continue;
        }
        const auto remaining = std::chrono::duration_cast<ShmSignaler::Timeout>(deadline - now);
        if (remaining.count() <= 0) {
            break;
        }
        if (m_ring->waitForWritable(pushNextChunk, remaining)) {
            break;
        }
    }

    if (total > 0 && m_flowController) {
        const bool throttled = m_flowController->update(m_ring->size());
        notifyBackpressure(throttled);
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

std::size_t ShmOutputChannel::sendBatch(Common::Compat::span<const ::Backend::MessageView> messages)
{
    if (!isValid() || messages.empty()) {
        return 0;
    }

    // Fast path: SHM inline/indirect frames carry a ShmSlotLease token, which causes
    // IOutputChannel::sendBatch() to bail out to per-item sends. Check specifically for
    // staged file leases (which require refcount passthrough) so normal SHM traffic hits
    // the single-CAS batched ring push path.
    bool canBatchRaw = true;
    for (const auto& msg : messages) {
        if (!msg.isEnveloped() || ShmStagedStore::isStagedRef(msg)) {
            canBatchRaw = false;
            break;
        }
    }

    if (canBatchRaw) {
        Common::Memory::SmallSpanBuffer<Common::Compat::span<const std::byte>, 128> spans(messages.size());
        for (std::size_t i = 0; i < messages.size(); ++i) {
            spans[i] = messages[i].rawBuffer();
        }
        return sendBatch(spans.span(messages.size()));
    }

    std::size_t count = 0;
    for (const auto& msg : messages) {
        if (send(msg)) {
            ++count;
        }
    }
    return count;
}

} // namespace Proxy::Backend::Shm
