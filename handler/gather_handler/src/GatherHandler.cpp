#include "GatherHandler.hpp"
#include "backend/IBackend.hpp"
#include "backend/message/EnvelopeEncoder.hpp"
#include "backend/message/MessageView.hpp"
#include "core/config/Configuration.hpp"
#include "core/pipeline/InspectionHeader.hpp"
#include "core/pipeline/InspectionView.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <bitset>
#include <string>
#include <vector>

namespace Proxy::Handler {

bool GatherHandler::onConfigure(const Core::Config::Configuration& config)
{
    auto timeoutMs = config.getOr<std::int64_t>("gather.timeout_ms", 5000);
    m_timeout = std::chrono::milliseconds(std::max<std::int64_t>(1, timeoutMs));

    auto maxPending = config.getOr<std::int64_t>("gather.max_pending", 65536);
    m_maxPending = static_cast<std::size_t>(std::max<std::int64_t>(1, maxPending));

    PROXY_LOG_INFO("Configured with {} input channels, timeout={}ms, max_pending={}",
        inputChannels().size(), m_timeout.count(), m_maxPending);
    return true;
}

Core::Handler::StepAction GatherHandler::step()
{
    evictExpiredEntries();
    const auto interval = std::clamp(
        m_timeout / 2,
        std::chrono::milliseconds(10),
        std::chrono::milliseconds(250));
    return Core::Handler::RepeatAfter(interval);
}

void GatherHandler::evictExpiredEntries()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_expiryQueue.empty()) {
        return;
    }
    evictExpiredEntriesLocked(std::chrono::steady_clock::now());
}

void GatherHandler::evictExpiredEntriesLocked(std::chrono::steady_clock::time_point now)
{
    while (!m_expiryQueue.empty()) {
        const auto& [ingressTime, corrId] = m_expiryQueue.front();
        if (now - ingressTime <= m_timeout) {
            break;
        }
        auto it = m_pending.find(corrId);
        if (it != m_pending.end() && it->second.ingressTime == ingressTime) {
            PROXY_LOG_WARN("Message correlationId={} timed out waiting for splits ({}/{} received); discarding",
                it->first, std::bitset<32>(it->second.receivedMask).count(), it->second.totalSplits);
            m_pending.erase(it);
        }
        m_expiryQueue.pop_front();
    }
}

Backend::MessageResult GatherHandler::onMessageReceived(
    std::string_view channelName,
    const Backend::MessageView& message)
{
    auto inspViewOpt = Core::Pipeline::InspectionView::from(message);
    if (!inspViewOpt.has_value()) {
        PROXY_LOG_WARN("Received message on '{}' without valid InspectionHeader (protocol={:#x}); passing raw or dropping",
            channelName, static_cast<unsigned>(message.protocol().value()));
        return Backend::Dropped { .reason = "Missing valid InspectionHeader", .errorCode = 400 };
    }

    const auto& inspView = *inspViewOpt;
    const auto header = inspView.extractHeader();
    const auto corrId = header.correlationId;
    const auto splitIdx = header.splitIndex;
    const auto totalSplits = header.totalSplits;

    if (totalSplits == 0 || totalSplits > 32 || splitIdx >= totalSplits) {
        PROXY_LOG_WARN("Invalid inspection split bounds ({}/{}) for correlationId={} on channel '{}'; dropping",
            splitIdx, totalSplits, corrId, channelName);
        return Backend::Dropped { .reason = "Invalid inspection split index or totalSplits", .errorCode = 400 };
    }

    const std::uint32_t splitBit = 1u << splitIdx;
    const std::uint32_t requiredMask = (totalSplits == 32) ? 0xFFFFFFFFu : ((1u << totalSplits) - 1u);
    const bool isRejectedSplit = (header.verdict == Core::Pipeline::InspectionVerdict::Reject
        || header.verdict == Core::Pipeline::InspectionVerdict::Error);

    PROXY_LOG_DEBUG("Received split {}/{} for correlationId={} on channel '{}' with verdict={}",
        splitIdx, totalSplits, corrId, channelName, static_cast<int>(header.verdict));

    std::vector<std::byte> completedPayload;
    std::vector<std::byte> completedMetadata;
    Backend::ProtocolId originalProtocol { Backend::RawProtocol };
    bool shouldForward = false;
    bool shouldDropFast = false;
    std::string dropReason;
    int dropErrorCode = static_cast<int>(header.errorCode);

    {
        std::lock_guard<std::mutex> lock(m_mutex);

        auto it = m_pending.find(corrId);
        if (it == m_pending.end()) {
            const auto now = std::chrono::steady_clock::now();
            if (m_pending.size() >= m_maxPending) {
                evictExpiredEntriesLocked(now);
            }
            if (m_pending.size() >= m_maxPending) {
                PROXY_LOG_WARN("Pending gather table full (max_pending={}); dropping correlationId={}",
                    m_maxPending, corrId);
                return Backend::Dropped { .reason = "Gather pending table full", .errorCode = 503 };
            }

            if (isRejectedSplit) {
                PROXY_LOG_WARN("Early rejection for correlationId={} on split {}", corrId, splitIdx);
                if (totalSplits > 1) {
                    // Record a lightweight tombstone so late-arriving sibling splits are dropped
                    // immediately without re-allocating payload buffers.
                    PendingGatherEntry tombstone {
                        .correlationId = corrId,
                        .receivedMask = splitBit,
                        .requiredMask = requiredMask,
                        .totalSplits = totalSplits,
                        .protocol = message.protocol(),
                        .ingressTime = now,
                        .originalMetadata = { },
                        .payload = { },
                        .hasRejection = true,
                        .rejectionErrorCode = header.errorCode
                    };
                    m_pending.emplace(corrId, std::move(tombstone));
                    m_expiryQueue.emplace_back(now, corrId);
                }
                return Backend::Dropped { .reason = "Inspection split reported rejection", .errorCode = dropErrorCode };
            }

            auto origMetaSpan = inspView.extractMetadata();

            PendingGatherEntry entry {
                .correlationId = corrId,
                .receivedMask = 0,
                .requiredMask = requiredMask,
                .totalSplits = totalSplits,
                .protocol = message.protocol(), // Preserve original untouched protocol!
                .ingressTime = now,
                .originalMetadata = std::vector<std::byte>(origMetaSpan.begin(), origMetaSpan.end()),
                .payload = std::vector<std::byte>(message.payload().begin(), message.payload().end()),
                .hasRejection = false,
                .rejectionErrorCode = 0
            };
            it = m_pending.emplace(corrId, std::move(entry)).first;
            m_expiryQueue.emplace_back(now, corrId);
        }

        auto& entry = it->second;
        entry.receivedMask |= splitBit;

        if (entry.hasRejection || isRejectedSplit) {
            if (!entry.hasRejection) {
                entry.hasRejection = true;
                entry.rejectionErrorCode = header.errorCode;
                entry.payload = { };
                entry.originalMetadata = { };
            }
            dropErrorCode = static_cast<int>(entry.rejectionErrorCode);
            shouldDropFast = true;
            dropReason = "Inspection split reported rejection";
            if (entry.receivedMask == entry.requiredMask) {
                m_pending.erase(it);
            }
        } else if (entry.receivedMask == entry.requiredMask) {
            shouldForward = true;
            completedPayload = std::move(entry.payload);
            completedMetadata = std::move(entry.originalMetadata);
            originalProtocol = entry.protocol;
            m_pending.erase(it);
        }
    }

    if (shouldDropFast) {
        PROXY_LOG_WARN("Dropping correlationId={} due to inspector failure/rejection", corrId);
        return Backend::Dropped { .reason = dropReason, .errorCode = dropErrorCode };
    }

    if (!shouldForward) {
        return Backend::Consumed { };
    }

    auto& outChan = outputChannel();
    PROXY_LOG_DEBUG("All {} splits gathered for correlationId={} (restoring protocol={}, {} meta bytes); forwarding to '{}'",
        totalSplits, corrId, static_cast<unsigned>(originalProtocol.value()), completedMetadata.size(), outChan.name());

    const auto restoredMsg = Backend::EnvelopeEncoder::pack(
        originalProtocol,
        Common::Compat::span<const std::byte>(completedMetadata.data(), completedMetadata.size()),
        Common::Compat::span<const std::byte>(completedPayload.data(), completedPayload.size()),
        message.timestampNs());
    if (!restoredMsg) {
        PROXY_LOG_WARN("Could not restore gathered envelope: message exceeds envelope size limit");
        return Backend::Dropped { .reason = "Gathered message exceeds envelope size limit", .errorCode = 413 };
    }

    auto optView = Backend::MessageView::from(Common::Compat::span<const std::byte>(restoredMsg->data(), restoredMsg->size()));
    if (optView && outChan.send(*optView)) {
        return Backend::Forwarded { .channel = outChan.name() };
    }

    PROXY_LOG_WARN("Failed to forward gathered message to '{}'", outChan.name());
    return Backend::Dropped { .reason = "Failed to send to output channel", .errorCode = 500 };
}

} // namespace Proxy::Handler
