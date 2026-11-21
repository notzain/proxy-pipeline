#include "MessageDispatcher.hpp"
#include "backend/message/MessageView.hpp"
#include "common/diagnostics/RateLimitedLogging.hpp"
#include "common/memory/ParallelArray.hpp"
#include "core/telemetry/MetricsRegistry.hpp"
#include "log/Log.hpp"
#include <utility>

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

    Common::Memory::ParallelArray<128, Backend::MessageView, Backend::Lease> validBatch;
    std::size_t batchBytes = 0;

    for (const auto& frame : frames) {
        auto optView = frame.resolveMessageView();
        if (!optView) {
            frame.lease().reject();
            recordMalformedEnvelope(channelName, frame.size(), invalidEnvelopeCount, droppedCounter);
            continue;
        }

        validBatch.push_back(*optView, std::move(frame.lease()));
        validBatch.get<0>(validBatch.size() - 1).attachLease(validBatch.get<1>(validBatch.size() - 1));
        batchBytes += frame.size();
    }

    if (validBatch.empty()) {
        return;
    }

    auto& msgCounter = registry.counter(
        "messages_ingress_total", "Total messages received at ingress");
    auto& bytesCounter = registry.counter(
        "bytes_ingress_total", "Total bytes received at ingress");

    msgCounter.increment(validBatch.size());
    bytesCounter.increment(batchBytes);

    const auto messages = validBatch.span<0>();
    const auto batchLeases = validBatch.span<1>();
    if (handlerMutex) {
        std::lock_guard lock(*handlerMutex);
        handler.processBatch(channelName, messages, batchLeases);
    } else {
        handler.processBatch(channelName, messages, batchLeases);
    }
}

} // namespace Core::Threading::Detail
