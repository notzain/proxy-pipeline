#include "UdpIngressHandler.hpp"
#include "backend/IBackend.hpp"
#include "backend/channel/IOutputChannel.hpp"
#include "backend/message/MessageView.hpp"
#include "core/config/Configuration.hpp"
#include "core/net/UdpInputChannel.hpp"
#include "log/Log.hpp"
#include <utility>

namespace Proxy::Handler {

bool UdpIngressHandler::onConfigure(const Core::Config::Configuration& config)
{
    const auto outputChannelName = config.getOr<std::string>("ingress.output_channel", "ingress_out");

    // 1. Output channel is bound through backend channel registry
    try {
        m_outputChannel = backend().channels().bindOutputChannel(outputChannelName, config);
    } catch (const std::exception& e) {
        PROXY_LOG_ERROR("Failed to create pipeline output channel '{}': {}", outputChannelName, e.what());
        return false;
    }

    // 2. Input channel encapsulates external UDP network socket listening
    std::string host = config.getOr<std::string>("ingress.host", "0.0.0.0");
    int port = config.getOr<int>("ingress.port", 9000);
    int bufferSize = config.getOr<int>("ingress.buffer_size", 8 * 1024 * 1024);

    PROXY_LOG_INFO("Binding UDP network ingress on {}:{} (egress channel: '{}')...", host, port, m_outputChannel->name());

    auto udpChannel = std::make_unique<Core::Net::UdpInputChannel>(
        "udp_network_ingress",
        std::move(host),
        static_cast<std::uint16_t>(port),
        static_cast<std::size_t>(bufferSize));

    backend().channels().registerInputChannel(std::move(udpChannel));
    backend().channels().bindRoute("udp_network_ingress", outputChannelName);
    return true;
}

Backend::MessageResult UdpIngressHandler::onMessageReceived(std::string_view channelName, const Backend::MessageView& message)
{
    if (!m_outputChannel) {
        PROXY_LOG_WARN("No output channel is available for forwarding");
        return Backend::Dropped {
            .reason = "No output channel available for forwarding",
            .errorCode = 500
        };
    }

    const auto outputChannelName = m_outputChannel->name();
    PROXY_LOG_DEBUG("Received datagram ({} bytes payload, {} bytes metadata) on '{}'. Forwarding to '{}'...",
        message.payload().size(), message.metadata().size(), channelName, outputChannelName);

    if (!m_outputChannel->send(message)) {
        PROXY_LOG_WARN("Failed to forward datagram to '{}'", outputChannelName);
    }
    return Backend::Forwarded { .channel = outputChannelName };
}

void UdpIngressHandler::onBatchReceived(
    std::string_view channelName,
    Common::Compat::span<const Backend::MessageView> messages,
    Common::Compat::span<Backend::MessageResult> outResults)
{
    const auto count = std::min(messages.size(), outResults.size());
    if (!m_outputChannel) {
        PROXY_LOG_WARN("No output channel is available for batch forwarding");
        for (std::size_t i = 0; i < count; ++i) {
            outResults[i] = Backend::Dropped {
                .reason = "No output channel available for forwarding",
                .errorCode = 500
            };
        }
        return;
    }

    const auto outputChannelName = m_outputChannel->name();
    for (std::size_t i = 0; i < count; ++i) {
        outResults[i] = Backend::Forwarded { .channel = outputChannelName };
    }
    if (messages.empty())
        return;

    PROXY_LOG_DEBUG("Received batch of {} datagram(s) on '{}'. Forwarding to '{}'...",
        messages.size(), channelName, outputChannelName);

    m_outputChannel->sendBatch(messages);
}

} // namespace Proxy::Handler
