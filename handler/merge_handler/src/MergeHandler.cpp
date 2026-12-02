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
    PROXY_LOG_DEBUG("Input channel '{}' received message ({} bytes payload), redirecting to '{}'...",
        channelName, message.payload().size(), outChan.name());

    return forwardTo(outChan, message);
}

void MergeHandler::onBatchReceived(
    std::string_view channelName,
    Common::Compat::span<const Backend::MessageView> messages,
    Common::Compat::span<Backend::MessageResult> outResults)
{
    if (messages.empty())
        return;

    auto& outChan = outputChannel();
    PROXY_LOG_DEBUG("Input channel '{}' received batch of {} messages, redirecting to '{}'...",
        channelName, messages.size(), outChan.name());

    forwardBatchTo(outChan, messages, outResults);
}

} // namespace Proxy::Handler
