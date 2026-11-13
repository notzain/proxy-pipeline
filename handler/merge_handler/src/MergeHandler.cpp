#include "MergeHandler.hpp"
#include "backend/IBackend.hpp"
#include "backend/message/MessageView.hpp"
#include "core/config/ConfigReader.hpp"
#include "core/config/Configuration.hpp"
#include "log/Log.hpp"
#include <utility>
#include <vector>

namespace Proxy::Handler {

bool MergeHandler::onConfigure(const Core::Config::Configuration& config)
{
    std::string outChannelName = config.getOr<std::string>("merge.output_channel", "pipe_out");
    auto inChannelNamesOpt = Core::Config::get<std::vector<std::string>>(config, "merge.input_channels");
    if (!inChannelNamesOpt || inChannelNamesOpt->empty()) {
        PROXY_LOG_ERROR("MergeHandler requires 'merge.input_channels' configured as a non-empty array of channel names");
        return false;
    }

    const auto& inChannelNames = *inChannelNamesOpt;

    try {
        m_outputChannel = backend().channels().bindOutput(outChannelName, config);

        for (const auto& inName : inChannelNames) {
            auto inChan = backend().channels().bindInput(inName, config);
            m_inputChannelsList.push_back(&inChan.get());
        }
        backend().channels().connect(inChannelNames, outChannelName);
        return true;
    } catch (const std::exception& e) {
        PROXY_LOG_ERROR("Failed to configure merge routes: {}", e.what());
        return false;
    }
}

Backend::MessageResult MergeHandler::onMessageReceived(std::string_view channelName, const Backend::MessageView& message)
{
    std::string_view outName = m_outputChannel ? m_outputChannel->name() : "";
    PROXY_LOG_INFO("Input channel '{}' received message ({} bytes payload), redirecting to '{}'...",
        channelName, message.payload().size(), outName);

    if (m_outputChannel) {
        if (!m_outputChannel->send(message)) {
            PROXY_LOG_WARN("Failed to redirect message to output channel '{}'", outName);
        }
    } else {
        PROXY_LOG_WARN("Output channel '{}' not found", outName);
    }
    return Backend::Forwarded { .channel = outName };
}

void MergeHandler::onBatchReceived(
    std::string_view channelName,
    Common::Compat::span<const Backend::MessageView> messages,
    Common::Compat::span<Backend::MessageResult> outResults)
{
    std::string_view outName = m_outputChannel ? m_outputChannel->name() : "";
    const auto count = std::min(messages.size(), outResults.size());
    for (std::size_t i = 0; i < count; ++i) {
        outResults[i] = Backend::Forwarded { .channel = outName };
    }
    if (messages.empty())
        return;

    PROXY_LOG_DEBUG("Input channel '{}' received batch of {} messages, redirecting to '{}'...",
        channelName, messages.size(), outName);

    if (m_outputChannel) {
        std::size_t sent = m_outputChannel->sendBatch(messages);
        if (sent < messages.size()) {
            PROXY_LOG_WARN("Only {}/{} messages redirected to output channel '{}'",
                sent, messages.size(), outName);
        }
    } else {
        PROXY_LOG_WARN("Output channel '{}' not found for sendBatch", outName);
    }
}

} // namespace Proxy::Handler
