#include "ScatterHandler.hpp"
#include "backend/IBackend.hpp"
#include "backend/message/MessageView.hpp"
#include "core/config/Configuration.hpp"
#include "core/pipeline/InspectionHeader.hpp"
#include "core/pipeline/InspectionView.hpp"
#include "log/Log.hpp"
#include <sstream>
#include <string>
#include <vector>

namespace {
std::vector<std::string> splitString(std::string_view str, char delimiter)
{
    std::vector<std::string> tokens;
    std::string token;
    std::istringstream tokenStream { std::string(str) };
    while (std::getline(tokenStream, token, delimiter)) {
        auto start = token.find_first_not_of(" \t\r\n");
        if (start != std::string::npos) {
            auto end = token.find_last_not_of(" \t\r\n");
            tokens.push_back(token.substr(start, end - start + 1));
        }
    }
    return tokens;
}
} // namespace

namespace Proxy::Handler {

void ScatterHandler::addOutputChannel(Common::Memory::ObserverPtr<Backend::IOutputChannel> channel)
{
    if (channel) {
        m_extraOutputChannels.push_back(channel);
    }
}

Backend::MessageResult ScatterHandler::onMessageReceived(
    std::string_view channelName,
    const Backend::MessageView& message)
{
    std::vector<Common::Memory::ObserverPtr<Backend::IOutputChannel>> allChannels = outputChannels();
    for (auto ch : m_extraOutputChannels) {
        allChannels.push_back(ch);
    }

    if (allChannels.empty()) {
        PROXY_LOG_WARN("No output channels configured; dropping message");
        return Backend::Dropped { .reason = "No output channels configured", .errorCode = 500 };
    }

    const auto correlationId = m_nextCorrelationId.fetch_add(1, std::memory_order_relaxed);
    const auto totalSplits = static_cast<std::uint16_t>(allChannels.size());

    PROXY_LOG_DEBUG("Channel '{}' received message ({} bytes, protocol={}), scattering correlationId={} to {} branches...",
        channelName, message.payload().size(), static_cast<unsigned>(message.protocol().value()), correlationId, totalSplits);

    for (std::uint16_t i = 0; i < totalSplits; ++i) {
        Core::Pipeline::InspectionHeader header {
            .magic = Core::Pipeline::PipelineInspectionMagic,
            .correlationId = correlationId,
            .totalSplits = totalSplits,
            .splitIndex = i,
            .verdict = Core::Pipeline::InspectionVerdict::Pending,
            .errorCode = 0,
            .originalMetadataLength = static_cast<std::uint16_t>(message.metadata().size())
        };

        const auto packedEnvelope = Core::Pipeline::InspectionView::pack(message, header);
        if (!packedEnvelope) {
            PROXY_LOG_ERROR("Could not serialize inspection envelope for branch {}", i);
            return Backend::Dropped { .reason = "Inspection envelope exceeds envelope size limit", .errorCode = 413 };
        }

        auto optView = Backend::MessageView::from(Common::Compat::span<const std::byte>(packedEnvelope->data(), packedEnvelope->size()));
        if (!optView) {
            PROXY_LOG_ERROR("Failed to serialize inspection envelope for branch {}", i);
            continue;
        }

        auto outChan = allChannels[i];
        if (outChan && !outChan->send(*optView)) {
            PROXY_LOG_WARN("Failed to send split {} to branch '{}'", i, outChan->name());
        }
    }

    return Backend::Forwarded { };
}

} // namespace Proxy::Handler
