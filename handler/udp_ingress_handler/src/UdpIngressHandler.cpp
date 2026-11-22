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
    // 1. Output channel is already configured and validated by SourceHandler (1 output channel)
    const auto outputChannelName = outputChannel().name();

    // 2. Input channel encapsulates external UDP network socket listening
    std::string host = config.getOr<std::string>("ingress.host", "0.0.0.0");
    int port = config.getOr<int>("ingress.port", 9000);
    int bufferSize = config.getOr<int>("ingress.buffer_size", 8 * 1024 * 1024);

    PROXY_LOG_INFO("Binding UDP network ingress on {}:{} (egress channel: '{}')...", host, port, outputChannelName);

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
    const auto outputChannelName = outputChannel().name();
    PROXY_LOG_DEBUG("Received datagram ({} bytes payload, {} bytes metadata) on '{}'. Forwarding to '{}'...",
        message.payload().size(), message.metadata().size(), channelName, outputChannelName);

    auto res = tryForwardTo(outputChannel(), message);
    if (res.isErr()) {
        PROXY_LOG_WARN("Failed to forward datagram to '{}'", outputChannelName);
        return res.unwrapErr();
    }
    return res.unwrap();
}

void UdpIngressHandler::onBatchReceived(
    std::string_view channelName,
    Common::Compat::span<const Backend::MessageView> messages,
    Common::Compat::span<Backend::MessageResult> outResults)
{
    const auto count = std::min(messages.size(), outResults.size());
    if (count == 0) {
        return;
    }

    const auto outputChannelName = outputChannel().name();
    PROXY_LOG_DEBUG("Received batch of {} datagram(s) on '{}'. Forwarding to '{}'...",
        count, channelName, outputChannelName);

    const std::size_t sent = forwardBatchTo(outputChannel(), messages.subspan(0, count), outResults);
    if (sent < count) {
        PROXY_LOG_WARN("Failed to forward {}/{} datagram(s) to '{}'", count - sent, count, outputChannelName);
    }
}

} // namespace Proxy::Handler
