#pragma once

#include "core/handler/IHandler.hpp"
#include <string>
#include <string_view>
#include <vector>

namespace Proxy::Handler {

/**
 * @brief Merge / Fan-in handler that consumes messages from multiple input channels
 * and redirects each incoming message to a single output channel.
 */
class MergeHandler : public Core::Handler::IHandler {
public:
    explicit MergeHandler(::Backend::IBackend& backend) noexcept
        : Core::Handler::IHandler(backend, Core::Handler::TopologySpec::fanIn())
    {
    }
    ~MergeHandler() override = default;

    /**
     * @brief Callback invoked when a message arrives on any registered input channel.
     * Forwards the message buffer to the target output channel.
     *
     * @param channelName Name of the input channel that received the message.
     * @param message Enveloped message view.
     */
    Backend::MessageResult onMessageReceived(std::string_view channelName, const Backend::MessageView& message) override;

    /**
     * @brief Callback invoked when a batch of messages arrives on any registered input channel.
     * Forwards the messages in the batch to the target output channel via vectorized sendBatch().
     *
     * @param channelName Name of the input channel that received the messages.
     * @param messages Non-owning view of received enveloped messages.
     */
    void onBatchReceived(
        std::string_view channelName,
        Common::Compat::span<const Backend::MessageView> messages,
        Common::Compat::span<Backend::MessageResult> outResults) override;
};

} // namespace Proxy::Handler
