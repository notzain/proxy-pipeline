#include "SplitHandler.hpp"
#include "backend/IBackend.hpp"
#include "backend/message/MessageView.hpp"
#include "core/config/Configuration.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <string>
#include <vector>

namespace Proxy::Handler {

Backend::MessageResult SplitHandler::onMessageReceived(std::string_view channelName, const Backend::MessageView& message)
{
    PROXY_LOG_DEBUG("Channel '{}' received message ({} bytes payload), splitting to output channels...",
        channelName, message.payload().size());
    std::size_t forwarded = 0;
    for (auto outChan : outputChannels()) {
        if (outChan && outChan->send(message)) {
            forwarded++;
        }
    }
    PROXY_LOG_DEBUG("Successfully forwarded message to {} output channels", forwarded);
    if (forwarded == 0 && !outputChannels().empty()) {
        return Backend::Dropped {
            .reason = "Egress output channel send failure",
            .errorCode = 503
        };
    }
    return Backend::Forwarded { };
}

void SplitHandler::onBatchReceived(
    std::string_view channelName,
    Common::Compat::span<const Backend::MessageView> messages,
    Common::Compat::span<Backend::MessageResult> outResults)
{
    const auto count = std::min(messages.size(), outResults.size());
    for (std::size_t i = 0; i < count; ++i) {
        outResults[i] = Backend::Forwarded { };
    }
    if (messages.empty())
        return;

    PROXY_LOG_DEBUG("Channel '{}' received batch of {} messages, splitting...", channelName, messages.size());

    std::size_t maxSent = 0;
    for (auto outChan : outputChannels()) {
        if (outChan) {
            maxSent = std::max(maxSent, outChan->sendBatch(messages));
        }
    }
    if (!outputChannels().empty() && maxSent < count) {
        for (std::size_t i = maxSent; i < count; ++i) {
            outResults[i] = Backend::Dropped {
                .reason = "Egress output channel send failure",
                .errorCode = 503
            };
        }
    }
}

} // namespace Proxy::Handler
