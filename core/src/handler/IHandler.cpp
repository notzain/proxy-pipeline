#include "core/handler/IHandler.hpp"
#include "backend/IBackend.hpp"
#include "backend/message/IngressFrame.hpp"
#include "backend/message/MessageView.hpp"
#include "common/compat/Time.hpp"
#include "common/memory/Borrow.hpp"
#include "common/memory/BufferPool.hpp"
#include "common/memory/SmallSpanBuffer.hpp"
#include "core/telemetry/MetricsRegistry.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <stdexcept>

namespace Core::Handler {

namespace {

    void observeMessageLatencies(Common::Compat::span<const Backend::MessageView> messages)
    {
        uint64_t nowNs = 0;
        Telemetry::Histogram* latencyHist = nullptr;
        for (const auto& message : messages) {
            const uint64_t tsNs = message.timestampNs();
            if (tsNs == 0) {
                continue;
            }
            if (latencyHist == nullptr) {
                latencyHist = &Telemetry::MetricsRegistry::instance().messageProcessingLatencyHistogram();
                nowNs = Common::Compat::toEpochNs(Common::Compat::nowUtc());
            }
            if (nowNs >= tsNs) {
                const double durationUs = static_cast<double>(nowNs - tsNs) / 1000.0;
                latencyHist->observe(durationUs);
            }
        }
    }

    void reportBackendResults(
        ::Backend::IBackend& backend,
        std::string_view channelName,
        Common::Compat::span<const Backend::MessageView> messages,
        Common::Compat::span<const ::Backend::MessageResult> results)
    {
        if (!backend.tracksMessageResults()) {
            return;
        }
        for (std::size_t i = 0; i < messages.size(); ++i) {
            backend.onMessageResult(channelName, messages[i].rawBuffer(), results[i]);
        }
    }

    void divertDroppedToRejectChannel(
        Common::Memory::ObserverPtr<::Backend::IOutputChannel> rejectChannel,
        Common::Compat::span<const Backend::MessageView> messages,
        Common::Compat::span<const ::Backend::MessageResult> results)
    {
        if (!rejectChannel) {
            return;
        }
        auto& dlqOverflowCounter = Telemetry::MetricsRegistry::instance().dlqOverflowDroppedCounter();
        for (std::size_t i = 0; i < messages.size(); ++i) {
            if (!results[i].is<::Backend::Dropped>()) {
                continue;
            }
            const auto status = rejectChannel->sendWithStatus(messages[i]);
            if (status == ::Backend::ChannelSendStatus::QueueFull) {
                dlqOverflowCounter.increment();
                PROXY_LOG_WARN("Reject channel '{}' is full; dropped message discarded", rejectChannel->name());
            }
        }
    }

    void settleFrames(
        Common::Compat::span<const Backend::IngressFrame> frames,
        Common::Compat::span<const std::size_t> validIndices,
        Common::Compat::span<const ::Backend::MessageResult> results)
    {
        const auto settleCount = std::min(validIndices.size(), results.size());
        constexpr std::size_t ReleaseBatchCap = 64;
        std::array<std::uint32_t, ReleaseBatchCap> pooledIndices { };
        std::size_t pooledCount = 0;
        Common::Memory::BufferPool* activePool = nullptr;

        auto flushPooled = [&]() noexcept {
            if (pooledCount > 0 && activePool != nullptr) {
                activePool->releaseBatch(
                    Common::Compat::span<const std::uint32_t>(pooledIndices.data(), pooledCount));
                pooledCount = 0;
                activePool = nullptr;
            }
        };

        for (std::size_t k = 0; k < settleCount; ++k) {
            const auto idx = validIndices[k];
            if (idx >= frames.size()) {
                continue;
            }
            auto& backing = frames[idx].backing();
            if (auto pooledRef = backing.get<::Backend::PooledFrameBacking>()) {
                auto& pooled = pooledRef->get();
                if (pooled.pool != nullptr) {
                    if (activePool != nullptr && (activePool != pooled.pool || pooledCount == ReleaseBatchCap)) {
                        flushPooled();
                    }
                    activePool = pooled.pool;
                    pooledIndices[pooledCount++] = pooled.blockIndex;
                    pooled.pool = nullptr;
                    pooled.payload = { };
                }
                continue;
            }

            const auto outcome = results[k].is<::Backend::Dropped>()
                ? ::Backend::Settlement::Reject
                : ::Backend::Settlement::Ack;
            frames[idx].settle(outcome);
        }
        flushPooled();
    }

    ::Backend::MessageResult makeForwardResult(std::string_view outName, bool succeeded)
    {
        if (succeeded) {
            return ::Backend::Forwarded { .channel = outName };
        }
        return ::Backend::Dropped {
            .reason = "Egress output channel send failure",
            .errorCode = 503
        };
    }

} // namespace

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
    observeMessageLatencies(messages);

    Common::Memory::SmallSpanBuffer<::Backend::MessageResult, 128> resultsBuffer(messages.size());
    auto resultsSpan = resultsBuffer.span(messages.size());
    onBatchReceived(channelName, messages, resultsSpan);

    reportBackendResults(m_backend, channelName, messages, resultsSpan);
    divertDroppedToRejectChannel(m_rejectChannel, messages, resultsSpan);
    settleFrames(frames, validIndices, resultsSpan);
}

::Backend::IBackend& IHandler::backend() noexcept
{
    return m_backend;
}

StepAction IHandler::step()
{
    return RepeatNever { };
}

Common::Types::Result<::Backend::Forwarded, ::Backend::Dropped> IHandler::tryForwardTo(
    ::Backend::IOutputChannel& channel,
    const ::Backend::MessageView& message)
{
    if (!channel.send(message)) {
        return Common::Types::Result<::Backend::Forwarded, ::Backend::Dropped>::err(
            ::Backend::Dropped {
                .reason = "Egress output channel send failure",
                .errorCode = 503 });
    }
    return Common::Types::Result<::Backend::Forwarded, ::Backend::Dropped>::ok(
        ::Backend::Forwarded { .channel = channel.name() });
}

::Backend::MessageResult IHandler::forwardTo(
    ::Backend::IOutputChannel& channel,
    const ::Backend::MessageView& message)
{
    auto res = tryForwardTo(channel, message);
    if (res.isErr()) {
        PROXY_LOG_WARN("Failed to forward message to output channel '{}'", channel.name());
        return res.unwrapErr();
    }
    return res.unwrap();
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

    // Gather scattered matches into a contiguous stack span so sendBatch() can
    // dispatch them in one vectorized transport call (e.g. sendmmsg) instead of N send()s.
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
        if (batchIdx < outResults.size()) {
            outResults[batchIdx] = makeForwardResult(outName, k < sentCount);
        }
    }
}

std::size_t IHandler::forwardBatchTo(
    ::Backend::IOutputChannel& channel,
    Common::Compat::span<const ::Backend::MessageView> messages,
    Common::Compat::span<::Backend::MessageResult> outResults)
{
    const std::size_t count = std::min(messages.size(), outResults.size());
    if (count == 0) {
        return 0;
    }

    const std::string_view outName = channel.name();
    const std::size_t sentCount = channel.sendBatch(messages.subspan(0, count));
    if (sentCount < count) {
        PROXY_LOG_WARN("Only {}/{} messages forwarded to output channel '{}'", sentCount, count, outName);
    }

    for (std::size_t i = 0; i < count; ++i) {
        outResults[i] = makeForwardResult(outName, i < sentCount);
    }
    return sentCount;
}

} // namespace Core::Handler
