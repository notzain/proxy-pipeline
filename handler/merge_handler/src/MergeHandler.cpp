#include "MergeHandler.hpp"
#include "backend/IBackend.hpp"
#include "backend/message/MessageView.hpp"
#include "core/config/Configuration.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <utility>
#include <vector>

namespace Proxy::Handler {

Backend::MessageResult MergeHandler::onMessageReceived(std::string_view channelName, const Backend::MessageView& message)
{
    auto& outChan = outputChannel();
    std::string_view outName = outChan.name();
    PROXY_LOG_INFO("Input channel '{}' received message ({} bytes payload), redirecting to '{}'...",
        channelName, message.payload().size(), outName);

    if (!outChan.send(message)) {
        PROXY_LOG_WARN("Failed to redirect message to output channel '{}'", outName);
    }
    return Backend::Forwarded { .channel = outName };
}

void MergeHandler::onBatchReceived(
    std::string_view channelName,
    Common::Compat::span<const Backend::MessageView> messages,
    Common::Compat::span<Backend::MessageResult> outResults)
{
    auto& outChan = outputChannel();
    std::string_view outName = outChan.name();
    const auto count = std::min(messages.size(), outResults.size());
    for (std::size_t i = 0; i < count; ++i) {
        outResults[i] = Backend::Forwarded { .channel = outName };
    }
    if (messages.empty())
        return;

    PROXY_LOG_DEBUG("Input channel '{}' received batch of {} messages, redirecting to '{}'...",
        channelName, messages.size(), outName);

    std::size_t sent = outChan.sendBatch(messages);
    if (sent < messages.size()) {
        PROXY_LOG_WARN("Only {}/{} messages redirected to output channel '{}'",
            sent, messages.size(), outName);
    }
}

} // namespace Proxy::Handler
