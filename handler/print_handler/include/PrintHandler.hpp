#pragma once

#include "common/compat/Span.hpp"
#include "core/handler/SinkHandler.hpp"
#include <string_view>
#include <vector>

namespace Proxy::Handler {

/**
 * @brief Handler that implements Core::Handler::SinkHandler,
 * printing any received messages to standard output.
 */
class PrintHandler : public Core::Handler::SinkHandler {
public:
    using Core::Handler::SinkHandler::SinkHandler;
    ~PrintHandler() override = default;

    /**
     * @brief Prints the received enveloped message payload to standard output using fmt.
     *
     * @param channelName Name of the channel that received the message.
     * @param message Non-owning view of the received enveloped message.
     */
    Backend::MessageResult onMessageReceived(std::string_view channelName, const Backend::MessageView& message) override;

    /**
     * @brief Batch printing hook for incoming message batches.
     *
     * @param channelName Name of the channel that received the messages.
     * @param messages Non-owning view of received enveloped messages.
     */
    void onBatchReceived(
        std::string_view channelName,
        Common::Compat::span<const Backend::MessageView> messages,
        Common::Compat::span<Backend::MessageResult> outResults) override;
};

} // namespace Proxy::Handler
