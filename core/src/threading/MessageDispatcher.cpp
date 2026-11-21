#include "MessageDispatcher.hpp"
#include "backend/message/MessageView.hpp"
#include "common/diagnostics/RateLimitedLogging.hpp"
#include "common/memory/ParallelArray.hpp"
#include "core/telemetry/MetricsRegistry.hpp"
#include "log/Log.hpp"
#include <optional>
#include <utility>

namespace Core::Threading::Detail {

namespace {

    /**
     * @brief Resolves a MessageView for an incoming packet, using raw wrapping for leased views,
     *        reusing a pre-parsed view when available, or parsing from the wire buffer.
     */
    std::optional<Backend::MessageView> resolveMessageView(
        Common::Compat::span<const std::byte> rawMessage,
        bool isRaw,
        const std::optional<Backend::MessageView>* preParsed) noexcept
    {
        // Raw payloads (e.g. leased vendor memory) carry no wire header and are never parsed as envelopes,
        // so a payload that happens to resemble a header cannot be misinterpreted.
        if (isRaw) {
            return Backend::MessageView(rawMessage);
        }
        if (preParsed && preParsed->has_value()) {
            return *preParsed;
        }
        return Backend::MessageView::from(rawMessage);
    }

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

    void invokeHandlerBatch(
        Handler::IHandler& handler,
        std::string_view channelName,
        Common::Memory::ParallelArray<32, Backend::MessageView, Backend::Lease>& validBatch,
        bool hasLeases,
        std::size_t batchBytes,
        std::mutex* handlerMutex)
    {
        if (validBatch.empty()) {
            return;
        }

        auto& registry = Telemetry::MetricsRegistry::instance();
        auto& s_msgCounter = registry.counter(
            "messages_ingress_total", "Total messages received at ingress");
        auto& s_bytesCounter = registry.counter(
            "bytes_ingress_total", "Total bytes received at ingress");

        s_msgCounter.increment(validBatch.size());
        s_bytesCounter.increment(batchBytes);

        const auto messages = validBatch.span<0>();
        const auto batchLeases = hasLeases
            ? validBatch.span<1>()
            : Common::Compat::span<Backend::Lease>();
        if (handlerMutex) {
            std::lock_guard lock(*handlerMutex);
            handler.processBatch(channelName, messages, batchLeases);
        } else {
            handler.processBatch(channelName, messages, batchLeases);
        }
    }

} // namespace

void dispatchReceivedSlots(
    Handler::IHandler& handler,
    std::string_view channelName,
    Common::Compat::span<::Backend::BufferSlot> slots,
    std::size_t& invalidEnvelopeCount,
    std::mutex* handlerMutex)
{
    auto& droppedCounter = Telemetry::MetricsRegistry::instance().counter(
        "messages_dropped_total", "Total malformed messages dropped");

    Common::Memory::ParallelArray<32, Backend::MessageView, Backend::Lease> validBatch;
    std::size_t batchBytes = 0;

    for (auto& slot : slots) {
        const auto rawMessage = slot.filledSpan();
        const bool isRaw = (slot.format() == Backend::PayloadFormat::Raw);
        auto optView = resolveMessageView(rawMessage, isRaw, nullptr);
        if (!optView) {
            slot.lease.reject();
            recordMalformedEnvelope(channelName, rawMessage.size(), invalidEnvelopeCount, droppedCounter);
            continue;
        }

        validBatch.push_back(*optView, std::move(slot.lease));
        validBatch.get<0>(validBatch.size() - 1).attachLease(validBatch.get<1>(validBatch.size() - 1));
        batchBytes += rawMessage.size();
    }

    invokeHandlerBatch(handler, channelName, validBatch, true, batchBytes, handlerMutex);
}

void dispatchReceivedTasks(
    Handler::IHandler& handler,
    std::string_view channelName,
    Common::Compat::span<const MessageTask> tasks,
    std::size_t& invalidEnvelopeCount,
    std::mutex* handlerMutex)
{
    auto& droppedCounter = Telemetry::MetricsRegistry::instance().counter(
        "messages_dropped_total", "Total malformed messages dropped");

    Common::Memory::ParallelArray<32, Backend::MessageView, Backend::Lease> validBatch;
    std::size_t batchBytes = 0;

    for (const auto& task : tasks) {
        const auto rawMessage = task.payload();
        const bool isRaw = (task.format() == Backend::PayloadFormat::Raw);
        const auto preParsed = task.parsedView();
        auto optView = resolveMessageView(rawMessage, isRaw, &preParsed);
        if (!optView) {
            task.lease().reject();
            recordMalformedEnvelope(channelName, rawMessage.size(), invalidEnvelopeCount, droppedCounter);
            continue;
        }

        validBatch.push_back(*optView, std::move(task.lease()));
        validBatch.get<0>(validBatch.size() - 1).attachLease(validBatch.get<1>(validBatch.size() - 1));
        batchBytes += rawMessage.size();
    }

    invokeHandlerBatch(handler, channelName, validBatch, true, batchBytes, handlerMutex);
}

void dispatchReceivedBatch(
    Handler::IHandler& handler,
    std::string_view channelName,
    Common::Compat::span<const Common::Compat::span<const std::byte>> rawMessages,
    Common::Compat::span<const ::Backend::PayloadFormat> formats,
    Common::Compat::span<::Backend::Lease> leases,
    std::size_t& invalidEnvelopeCount,
    std::mutex* handlerMutex,
    Common::Compat::span<const std::optional<::Backend::MessageView>> preParsedViews)
{
    auto& droppedCounter = Telemetry::MetricsRegistry::instance().counter(
        "messages_dropped_total", "Total malformed messages dropped");

    Common::Memory::ParallelArray<32, Backend::MessageView, Backend::Lease> validBatch;
    const bool hasLeases = !leases.empty();
    const bool hasPreParsed = (preParsedViews.size() == rawMessages.size());
    std::size_t batchBytes = 0;

    for (std::size_t i = 0; i < rawMessages.size(); ++i) {
        const auto rawMessage = rawMessages[i];
        const bool isRaw = !formats.empty() && formats[i] == Backend::PayloadFormat::Raw;
        const auto* preParsed = hasPreParsed ? &preParsedViews[i] : nullptr;
        auto optView = resolveMessageView(rawMessage, isRaw, preParsed);
        if (!optView) {
            if (hasLeases) {
                leases[i].reject();
            }
            recordMalformedEnvelope(channelName, rawMessage.size(), invalidEnvelopeCount, droppedCounter);
            continue;
        }

        if (hasLeases) {
            validBatch.push_back(*optView, std::move(leases[i]));
            validBatch.get<0>(validBatch.size() - 1).attachLease(validBatch.get<1>(validBatch.size() - 1));
        } else {
            validBatch.push_back(*optView, Backend::Lease { });
        }
        batchBytes += rawMessage.size();
    }

    invokeHandlerBatch(handler, channelName, validBatch, hasLeases, batchBytes, handlerMutex);
}

} // namespace Core::Threading::Detail
