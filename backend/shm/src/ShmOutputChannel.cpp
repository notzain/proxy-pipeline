#include "backend/shm/ShmOutputChannel.hpp"
#include "ShmStagedFileLease.hpp"
#include "backend/message/EnvelopeHeader.hpp"
#include "backend/message/MessageView.hpp"
#include "backend/shm/ShmRingBuffer.hpp"
#include "common/diagnostics/RateLimitedLogging.hpp"
#include "common/memory/SmallSpanBuffer.hpp"
#include "log/Log.hpp"
#include <limits>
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

template <typename NotifyFn, typename PushFn>
::Backend::ChannelSendStatus pushWithBackpressure(
    ShmRingBuffer& ring,
    Common::Net::FlowController* flowController,
    std::string_view channelName,
    std::atomic<std::uint64_t>& timeoutCount,
    NotifyFn&& notifyFn,
    PushFn&& pushFn)
{
    auto finish = [&](bool wasEmpty) -> ::Backend::ChannelSendStatus {
        ShmSignaler::notifyOneIfWaiting(ring.notEmptySync(), wasEmpty);
        if (flowController) {
            bool throttled = flowController->update(ring.size());
            notifyFn(throttled);
            if (throttled) {
                return ::Backend::ChannelSendStatus::HighWatermarkReached;
            }
        }
        return ::Backend::ChannelSendStatus::Success;
    };

    bool wasEmpty = false;
    if (pushFn(&wasEmpty)) {
        return finish(wasEmpty);
    }

    auto start = std::chrono::steady_clock::now();
    constexpr auto timeout = std::chrono::seconds(2);

    for (int retry = 0; (std::chrono::steady_clock::now() - start) < timeout; ++retry) {
        if (retry < 64) {
            cpuPause();
        } else if (retry < 80) {
            std::this_thread::yield();
        } else if (ShmSignaler::waitUntil(
                       ring.notFullSync(),
                       [&]() { return pushFn(&wasEmpty); },
                       std::chrono::milliseconds(2))) {
            return finish(wasEmpty);
        }

        if (retry < 80 && pushFn(&wasEmpty)) {
            return finish(wasEmpty);
        }
    }

    const auto count = timeoutCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (Common::Diagnostics::shouldLogEventCount(count)) {
        PROXY_LOG_WARN("Backpressure timeout on channel '{channel}'",
            channelName, count);
    }
    return ::Backend::ChannelSendStatus::QueueFull;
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
        [&](bool* wasEmpty) { return m_ring->push(message, wasEmpty, format, timestampNs); });
}

::Backend::ChannelSendStatus ShmOutputChannel::sendEnvelopedWithStatus(
    const ::Backend::MessageView& message)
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
        [&](bool* wasEmpty) {
            return m_ring->pushEnveloped(
                message.version(),
                message.protocol(),
                message.timestampNs(),
                message.metadata(),
                message.payload(),
                wasEmpty);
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
        [&](bool* wasEmpty) { return m_ring->pushStagedRef(stagedPath, payloadSize, wasEmpty, format); });
}

::Backend::ChannelSendStatus ShmOutputChannel::sendWithStatus(Common::Compat::span<const std::byte> message)
{
    return sendSpanWithStatus(message, ::Backend::PayloadFormat::Enveloped);
}

::Backend::ChannelSendStatus ShmOutputChannel::sendWithStatus(const ::Backend::MessageView& message)
{
    if (auto lease = message.token(); lease && lease->settler() == &ShmStagedFileLease::settle) {
        auto* ctx = static_cast<ShmStagedFileLease*>(lease->context());
        if (ctx && ctx->header != nullptr
            && message.payload().data() == ctx->payloadPtr
            && message.payload().size() == ctx->payloadSize) {
            ctx->header->refCount.fetch_add(1, std::memory_order_acq_rel);
            const auto status = sendStagedRefWithStatus(ctx->path, ctx->mappedSize, ctx->format);
            if (!::Backend::isAccepted(status)) {
                if (ctx->header->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    std::error_code ec;
                    std::filesystem::remove(ctx->path, ec);
                }
            }
            return status;
        }
    }

    if (message.isEnveloped()) {
        return sendWithStatus(message.rawBuffer());
    }

    if (message.metadata().size() > std::numeric_limits<std::uint16_t>::max()) {
        return ::Backend::ChannelSendStatus::FatalError;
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

    bool wasEmpty = false;
    std::size_t total = m_ring->pushBatch(messages, &wasEmpty);
    if (total > 0) {
        ShmSignaler::notifyOneIfWaiting(m_ring->notEmptySync(), wasEmpty);
    }
    if (total == messages.size()) {
        return total;
    }

    auto start = std::chrono::steady_clock::now();
    constexpr auto timeout = std::chrono::seconds(2);

    auto pushNextChunk = [&]() -> bool {
        bool chunkWasEmpty = false;
        const std::size_t chunk = m_ring->pushBatch(messages.subspan(total), &chunkWasEmpty);
        if (chunk > 0) {
            ShmSignaler::notifyOneIfWaiting(m_ring->notEmptySync(), chunkWasEmpty);
            total += chunk;
        }
        return total == messages.size();
    };

    // If partial write due to ring capacity, retry with adaptive backpressure until deadline
    for (int retry = 0; total < messages.size() && (std::chrono::steady_clock::now() - start) < timeout; ++retry) {
        if (retry < 64) {
            cpuPause();
        } else if (retry < 256) {
            std::this_thread::yield();
        } else if (ShmSignaler::waitUntil(m_ring->notFullSync(), pushNextChunk, std::chrono::milliseconds(2))) {
            break;
        }
        if (retry < 256 && pushNextChunk()) {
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
    // ShmStagedFileLease (which requires refcount passthrough) so normal SHM traffic hits
    // the single-CAS batched ring push path.
    bool canBatchRaw = true;
    for (const auto& msg : messages) {
        if (!msg.isEnveloped()) {
            canBatchRaw = false;
            break;
        }
        if (auto lease = msg.token(); lease && lease->settler() == &ShmStagedFileLease::settle) {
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
