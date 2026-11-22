#include "MessageDispatcher.hpp"
#include "backend/message/MessageView.hpp"
#include "common/diagnostics/RateLimitedLogging.hpp"
#include "common/memory/SmallSpanBuffer.hpp"
#include "core/telemetry/MetricsRegistry.hpp"
#include "log/Log.hpp"
#include <chrono>
#include <thread>

namespace Core::Threading::Detail {

namespace {

    void recordMalformedEnvelope(
        std::string_view channelName,
        std::size_t rawSize,
        std::size_t& invalidEnvelopeCount,
        Telemetry::Counter& droppedCounter)
    {
        ++invalidEnvelopeCount;
        droppedCounter.increment();
        if (Common::Diagnostics::shouldLogEventCount(invalidEnvelopeCount)) {
            const auto bytes = rawSize;
            const auto droppedCount = invalidEnvelopeCount;
            PROXY_LOG_WARN("Invalid envelope received on channel '{channel}'",
                channelName, bytes, droppedCount);
        }
    }

    void recordIngressMetrics(std::size_t validCount, std::size_t batchBytes)
    {
        auto& registry = Telemetry::MetricsRegistry::instance();
        registry.counter("messages_ingress_total", "Total messages received at ingress").increment(validCount);
        registry.counter("bytes_ingress_total", "Total bytes received at ingress").increment(batchBytes);
    }

} // namespace

ChannelPollOutcome pollChannelBatch(
    ::Backend::IInputChannel& channel,
    Common::Compat::span<::Backend::IngressFrame> frames,
    Handler::IHandler::Timeout timeout)
{
    if (channel.isIngressPaused()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return { 0, true };
    }

    auto result = channel.receiveBatch(frames, timeout);
    const std::size_t receivedCount = result.isOk() ? result.unwrap() : result.unwrapErr().receivedCount;

    if (result.isOk() || result.unwrapErr().cause.is<Common::Net::ReceiveTimeout>()) {
        return { receivedCount, true };
    }

    const auto& cause = result.unwrapErr().cause;
    if (cause.is<Common::Net::ReceiveClosed>()) {
        PROXY_LOG_ERROR("Input channel '{channel}' is closed", channel.name());
    } else {
        PROXY_LOG_ERROR("Input channel '{channel}' failed: {errorMessage}", channel.name(), cause.message());
    }
    return { receivedCount, false };
}

void dispatchFrames(
    Handler::IHandler& handler,
    std::string_view channelName,
    Common::Compat::span<const ::Backend::IngressFrame> frames,
    std::size_t& invalidEnvelopeCount,
    std::mutex* handlerMutex)
{
    auto& droppedCounter = Telemetry::MetricsRegistry::instance().counter(
        "messages_dropped_total", "Total malformed messages dropped");

    // Stack-backed up to 128 frames to avoid heap allocations on the hot path.
    // Valid views are packed contiguously so handlers receive a dense span, while
    // validIndices maps each result back to its original IngressFrame for settlement.
    Common::Memory::SmallSpanBuffer<Backend::MessageView, 128> views(frames.size());
    Common::Memory::SmallSpanBuffer<std::size_t, 128> validIndices(frames.size());
    std::size_t validCount = 0;
    std::size_t batchBytes = 0;

    for (std::size_t i = 0; i < frames.size(); ++i) {
        auto optView = frames[i].resolveMessageView();
        if (!optView) {
            frames[i].reject();
            recordMalformedEnvelope(channelName, frames[i].size(), invalidEnvelopeCount, droppedCounter);
            continue;
        }

        views[validCount] = *optView;
        validIndices[validCount] = i;
        ++validCount;
        batchBytes += frames[i].size();
    }

    if (validCount == 0) {
        return;
    }

    recordIngressMetrics(validCount, batchBytes);

    const auto messagesSpan = views.span(validCount);
    const auto indicesSpan = validIndices.span(validCount);
    if (handlerMutex) {
        std::lock_guard lock(*handlerMutex);
        handler.processFrames(channelName, frames, indicesSpan, messagesSpan);
    } else {
        handler.processFrames(channelName, frames, indicesSpan, messagesSpan);
    }
}

} // namespace Core::Threading::Detail
