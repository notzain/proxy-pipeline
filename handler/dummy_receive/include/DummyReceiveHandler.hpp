#pragma once

#include "core/handler/SinkHandler.hpp"

namespace Proxy::Handler {

/**
 * @brief Test handler that registers an input channel and prints received messages.
 */
class DummyReceiveHandler : public Core::Handler::SinkHandler {
public:
    using Core::Handler::SinkHandler::SinkHandler;
    ~DummyReceiveHandler() override = default;

    /**
     * @brief Callback invoked when a message arrives on an input channel.
     *
     * @param channelName Name of the channel.
     * @param buffer Non-owning view of the raw byte buffer received.
     */
    Backend::MessageResult onMessageReceived(std::string_view channelName, const Backend::MessageView& message) override;
};

} // namespace Proxy::Handler
