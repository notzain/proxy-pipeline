#pragma once

#include "core/handler/IHandler.hpp"

namespace Proxy::Handler {

/**
 * @brief Test handler that registers an input channel and prints received messages.
 */
class DummyReceiveHandler : public Core::Handler::IHandler {
public:
    explicit DummyReceiveHandler(::Backend::IBackend& backend) noexcept
        : Core::Handler::IHandler(backend, Core::Handler::TopologySpec::sink())
    {
    }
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
