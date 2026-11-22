#include "core/handler/IHandler.hpp"
#include "backend/IBackend.hpp"
#include "backend/message/IngressFrame.hpp"
#include "backend/message/MessageView.hpp"
#include "common/compat/Time.hpp"
#include "common/memory/Borrow.hpp"
#include "common/memory/SmallSpanBuffer.hpp"
#include "core/telemetry/MetricsRegistry.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <chrono>
#include <stdexcept>

namespace Core::Handler {

IHandler::IHandler(::Backend::IBackend& backend) noexcept
    : m_backend(backend)
{
}

IHandler::~IHandler() = default;

bool IHandler::configure(const Config::Configuration& config)
{
    // Auto-bind reject / DLQ channel if specified in configuration
    if (config.has("reject_channel")) {
        auto rejectChName = config.getOr<std::string>("reject_channel", "");
        if (!rejectChName.empty()) {
            try {
                m_rejectChannel = m_backend.channels().bindOutput(rejectChName, config);
                PROXY_LOG_INFO("Configured reject channel '{}'", rejectChName);
            } catch (const std::exception& e) {
                PROXY_LOG_ERROR("Failed to bind reject channel '{}': {}", rejectChName, e.what());
                return false;
            }
        }
    }

    if (!configureChannels(config)) {
        return false;
    }

    return onConfigure(config);
}

std::size_t IHandler::inputChannelCount() const noexcept
{
    return m_backend.channels().inputChannelCount();
}

::Backend::MessageResult IHandler::onMessageReceived(std::string_view, const Backend::MessageView&)
{
    return ::Backend::Consumed { };
}

void IHandler::onBatchReceived(
    std::string_view channelName,
    Common::Compat::span<const Backend::MessageView> messages,
    Common::Compat::span<::Backend::MessageResult> outResults)
{
    const auto count = std::min(messages.size(), outResults.size());
    for (std::size_t i = 0; i < count; ++i) {
        outResults[i] = onMessageReceived(channelName, messages[i]);
    }
}

void IHandler::processBatch(
    std::string_view channelName,
    Common::Compat::span<const Backend::MessageView> messages)
{
    processFrames(channelName, { }, { }, messages);
}

void IHandler::processFrames(
    std::string_view channelName,
    Common::Compat::span<const Backend::IngressFrame> frames,
    Common::Compat::span<const std::size_t> validIndices,
    Common::Compat::span<const Backend::MessageView> messages)
{
    auto& latencyHist = Telemetry::MetricsRegistry::instance().latencyHistogram(
        "message_processing_duration_us", "Message transit and processing duration in microseconds");
    const uint64_t nowNs = Common::Compat::toEpochNs(Common::Compat::nowUtc());
    for (const auto& message : messages) {
        if (message.timestampNs() > 0 && nowNs >= message.timestampNs()) {
            double durationUs = static_cast<double>(nowNs - message.timestampNs()) / 1000.0;
            latencyHist.observe(durationUs);
        }
    }

    Common::Memory::SmallSpanBuffer<::Backend::MessageResult, 128> resultsBuffer(messages.size());
    auto resultsSpan = resultsBuffer.span(messages.size());
    onBatchReceived(channelName, messages, resultsSpan);

    if (m_backend.tracksMessageResults()) {
        for (std::size_t i = 0; i < messages.size(); ++i) {
            m_backend.onMessageResult(channelName, messages[i].rawBuffer(), resultsSpan[i]);
        }
    }

    // Divert any dropped messages to reject channel if configured
    if (m_rejectChannel) {
        auto& dlqOverflowCounter = Telemetry::MetricsRegistry::instance().counter(
            "dlq_overflow_dropped_total", "Total dropped messages lost due to full reject channel");
        for (std::size_t i = 0; i < messages.size(); ++i) {
            if (resultsSpan[i].is<::Backend::Dropped>()) {
                auto status = m_rejectChannel->sendWithStatus(messages[i]);
                if (status == ::Backend::ChannelSendStatus::QueueFull) {
                    dlqOverflowCounter.increment();
                    PROXY_LOG_WARN("Reject channel '{}' is full; dropped message discarded", m_rejectChannel->name());
                }
            }
        }
    }

    const auto settleCount = std::min(validIndices.size(), messages.size());
    for (std::size_t k = 0; k < settleCount; ++k) {
        const auto idx = validIndices[k];
        if (idx < frames.size()) {
            frames[idx].settle(resultsSpan[k].is<::Backend::Dropped>() ? ::Backend::Settlement::Reject : ::Backend::Settlement::Ack);
        }
    }
}

::Backend::IBackend& IHandler::backend() noexcept
{
    return m_backend;
}

void IHandler::step()
{
}

::Backend::MessageResult IHandler::forwardTo(
    ::Backend::IOutputChannel& channel,
    const ::Backend::MessageView& message)
{
    if (!channel.send(message)) {
        PROXY_LOG_WARN("Failed to forward message to output channel '{}'", channel.name());
        return ::Backend::Dropped {
            .reason = "Egress output channel send failure",
            .errorCode = 503
        };
    }
    return ::Backend::Forwarded { .channel = channel.name() };
}

void IHandler::forwardSelectedBatchTo(
    ::Backend::IOutputChannel& channel,
    Common::Compat::span<const ::Backend::MessageView> messages,
    Common::Compat::span<const std::size_t> selectedIndices,
    Common::Compat::span<::Backend::MessageResult> outResults)
{
    if (selectedIndices.empty()) {
        return;
    }

    const std::size_t count = selectedIndices.size();
    Common::Memory::SmallSpanBuffer<::Backend::MessageView, 128> selectedMessages(count);
    for (std::size_t k = 0; k < count; ++k) {
        selectedMessages[k] = messages[selectedIndices[k]];
    }

    const std::string_view outName = channel.name();
    const std::size_t sentCount = channel.sendBatch(selectedMessages.span(count));
    if (sentCount < count) {
        PROXY_LOG_WARN("Only {}/{} messages forwarded to output channel '{}'", sentCount, count, outName);
    }

    for (std::size_t k = 0; k < count; ++k) {
        const std::size_t batchIdx = selectedIndices[k];
        if (batchIdx >= outResults.size()) {
            continue;
        }
        if (k < sentCount) {
            outResults[batchIdx] = ::Backend::Forwarded { .channel = outName };
        } else {
            outResults[batchIdx] = ::Backend::Dropped {
                .reason = "Egress output channel send failure",
                .errorCode = 503
            };
        }
    }
}

void IHandler::forwardBatchTo(
    ::Backend::IOutputChannel& channel,
    Common::Compat::span<const ::Backend::MessageView> messages,
    Common::Compat::span<::Backend::MessageResult> outResults)
{
    const std::size_t count = std::min(messages.size(), outResults.size());
    if (count == 0) {
        return;
    }

    const std::string_view outName = channel.name();
    const std::size_t sentCount = channel.sendBatch(messages.subspan(0, count));
    if (sentCount < count) {
        PROXY_LOG_WARN("Only {}/{} messages forwarded to output channel '{}'", sentCount, count, outName);
    }

    for (std::size_t i = 0; i < count; ++i) {
        if (i < sentCount) {
            outResults[i] = ::Backend::Forwarded { .channel = outName };
        } else {
            outResults[i] = ::Backend::Dropped {
                .reason = "Egress output channel send failure",
                .errorCode = 503
            };
        }
    }
}

} // namespace Core::Handler
