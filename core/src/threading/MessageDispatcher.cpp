#include "MessageDispatcher.hpp"
#include "backend/message/MessageView.hpp"
#include "common/diagnostics/RateLimitedLogging.hpp"
#include "common/memory/SmallSpanBuffer.hpp"
#include "core/telemetry/MetricsRegistry.hpp"
#include "log/Log.hpp"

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

} // namespace

void dispatchFrames(
    Handler::IHandler& handler,
    std::string_view channelName,
    Common::Compat::span<const ::Backend::IngressFrame> frames,
    std::size_t& invalidEnvelopeCount,
    std::mutex* handlerMutex)
{
    auto& registry = Telemetry::MetricsRegistry::instance();
    auto& droppedCounter = registry.counter(
        "messages_dropped_total", "Total malformed messages dropped");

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

    auto& msgCounter = registry.counter(
        "messages_ingress_total", "Total messages received at ingress");
    auto& bytesCounter = registry.counter(
        "bytes_ingress_total", "Total bytes received at ingress");

    msgCounter.increment(validCount);
    bytesCounter.increment(batchBytes);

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
