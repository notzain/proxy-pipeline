#pragma once

#include "backend/channel/IInputChannel.hpp"
#include "backend/channel/IOutputChannel.hpp"
#include "backend/message/ProtocolId.hpp"
#include "common/memory/ObserverPtr.hpp"
#include "core/handler/IHandler.hpp"
#include "core/pipeline/InspectionHeader.hpp"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Proxy::Handler {

/**
 * @brief Pending assembly state for a scattered inspection packet.
 */
struct PendingGatherEntry {
    std::uint64_t correlationId { 0 };
    std::uint32_t receivedMask { 0 };
    std::uint32_t requiredMask { 0 };
    std::uint16_t totalSplits { 0 };
    Backend::ProtocolId protocol { Backend::RawProtocol };
    std::chrono::steady_clock::time_point ingressTime;
    std::vector<std::byte> originalMetadata;
    std::vector<std::byte> payload;
    bool hasRejection { false };
    std::uint32_t rejectionErrorCode { 0 };
};

/**
 * @brief GatherHandler aggregates parallel inspection splits and merges them back into a single packet.
 *
 * Verifies that all expected splits report successful verdicts before forwarding the packet
 * downstream to egress. Fast-drops packets on inspection rejection and evicts unmerged messages on timeout.
 */
class GatherHandler : public Core::Handler::IHandler {
public:
    explicit GatherHandler(::Backend::IBackend& backend) noexcept
        : Core::Handler::IHandler(backend, Core::Handler::TopologySpec::fanIn())
    {
    }
    ~GatherHandler() override = default;

    Core::Handler::StepAction step() override;

    Backend::MessageResult onMessageReceived(
        std::string_view channelName,
        const Backend::MessageView& message) override;

protected:
    bool onConfigure(const Core::Config::Configuration& config) override;

private:
    void evictExpiredEntries();
    void evictExpiredEntriesLocked(std::chrono::steady_clock::time_point now);

    std::mutex m_mutex;
    std::unordered_map<std::uint64_t, PendingGatherEntry> m_pending;
    std::deque<std::pair<std::chrono::steady_clock::time_point, std::uint64_t>> m_expiryQueue;
    std::chrono::milliseconds m_timeout { 5000 };
    std::size_t m_maxPending { 65536 };
};

} // namespace Proxy::Handler
