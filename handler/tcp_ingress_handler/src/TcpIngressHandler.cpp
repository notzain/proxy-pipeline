#include "TcpIngressHandler.hpp"
#include "backend/IBackend.hpp"
#include "backend/channel/IOutputChannel.hpp"
#include "backend/message/MessageView.hpp"
#include "core/config/Configuration.hpp"
#include "core/net/TcpInputChannel.hpp"
#include "core/net/framing/AutoFramingParser.hpp"
#include "core/net/framing/DelimiterFramingParser.hpp"
#include "core/net/framing/EnvelopeFramingParser.hpp"
#include "core/net/framing/LengthFramingParser.hpp"
#include "core/net/framing/RawChunkFramingParser.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <utility>

namespace Proxy::Handler {

bool TcpIngressHandler::onConfigure(const Core::Config::Configuration& config)
{
    // 1. Output channel is already configured and validated by SourceHandler (1 output channel)
    const auto outputChannelName = outputChannel().name();

    // 2. Input channel encapsulates external TCP network socket listening
    std::string host = config.getOr<std::string>("ingress.host", "0.0.0.0");
    int port = config.getOr<int>("ingress.port", 9000);
    int bufferSize = config.getOr<int>("ingress.buffer_size", 8 * 1024 * 1024);
    std::string framing = config.getOr<std::string>("ingress.framing", "auto");

    std::unique_ptr<Core::Net::Framing::IFramingParser> parser;
    if (framing == "length_prefixed") {
        int lengthBytes = config.getOr<int>("ingress.length_bytes", 4);
        std::string endianStr = config.getOr<std::string>("ingress.length_endian", "big");
        auto endianness = (endianStr == "little") ? Core::Net::Framing::Endianness::Little : Core::Net::Framing::Endianness::Big;
        bool incPrefix = config.getOr<bool>("ingress.length_includes_prefix", false);

        parser = std::make_unique<Core::Net::Framing::LengthFramingParser>(Core::Net::Framing::LengthFramingConfig {
            .lengthBytes = static_cast<std::size_t>(lengthBytes),
            .endianness = endianness,
            .lengthIncludesPrefix = incPrefix });
    } else if (framing == "delimiter") {
        std::string delim = config.getOr<std::string>("ingress.delimiter", "\n");
        bool strip = config.getOr<bool>("ingress.strip_delimiter", true);

        parser = std::make_unique<Core::Net::Framing::DelimiterFramingParser>(Core::Net::Framing::DelimiterFramingConfig {
            .delimiter = std::move(delim),
            .stripDelimiter = strip });
    } else if (framing == "raw") {
        parser = std::make_unique<Core::Net::Framing::RawChunkFramingParser>();
    } else if (framing == "envelope") {
        parser = std::make_unique<Core::Net::Framing::EnvelopeFramingParser>();
    } else {
        // Default to auto-sniffing
        parser = std::make_unique<Core::Net::Framing::AutoFramingParser>();
    }

    PROXY_LOG_INFO("Binding TCP network ingress on {}:{} [framing: '{}'] (egress channel: '{}')...",
        host, port, framing, outputChannelName);

    auto tcpChannel = std::make_unique<Core::Net::TcpInputChannel>(
        "tcp_network_ingress",
        std::move(host),
        static_cast<std::uint16_t>(port),
        std::move(parser),
        static_cast<std::size_t>(bufferSize));

    if (!tcpChannel->isListening()) {
        PROXY_LOG_ERROR("Failed to bind TCP network ingress on port {}", port);
        return false;
    }

    backend().channels().registerInputChannel(std::move(tcpChannel));
    backend().channels().bindRoute("tcp_network_ingress", outputChannelName);
    return true;
}

Backend::MessageResult TcpIngressHandler::onMessageReceived(std::string_view channelName, const Backend::MessageView& message)
{
    const auto outputChannelName = outputChannel().name();
    PROXY_LOG_DEBUG("Received TCP frame ({} bytes payload, {} bytes metadata) on '{}'. Forwarding to '{}'...",
        message.payload().size(), message.metadata().size(), channelName, outputChannelName);

    if (!outputChannel().send(message)) {
        PROXY_LOG_WARN("Failed to forward TCP frame to '{}'", outputChannelName);
    }
    return Backend::Forwarded { .channel = outputChannelName };
}

void TcpIngressHandler::onBatchReceived(
    std::string_view channelName,
    Common::Compat::span<const Backend::MessageView> messages,
    Common::Compat::span<Backend::MessageResult> outResults)
{
    const auto count = std::min(messages.size(), outResults.size());
    const auto outputChannelName = outputChannel().name();
    for (std::size_t i = 0; i < count; ++i) {
        outResults[i] = Backend::Forwarded { .channel = outputChannelName };
    }
    if (messages.empty()) {
        return;
    }

    PROXY_LOG_DEBUG("Received batch of {} TCP frame(s) on '{}'. Forwarding to '{}'...",
        messages.size(), channelName, outputChannelName);

    outputChannel().sendBatch(messages);
}

} // namespace Proxy::Handler
