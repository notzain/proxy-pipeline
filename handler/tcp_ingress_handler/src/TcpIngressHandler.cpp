#include "TcpIngressHandler.hpp"
#include "TcpIngressConfig.hpp"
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
    TcpIngressConfig cfg;
    if (!cfg.load(config)) {
        PROXY_LOG_ERROR("TcpIngressHandler: Configuration loading failed due to invalid parameter types");
        return false;
    }

    // 1. Output channel is already configured and validated by SourceHandler (1 output channel)
    const auto outputChannelName = outputChannel().name();

    // 2. Input channel encapsulates external TCP network socket listening
    std::unique_ptr<Core::Net::Framing::IFramingParser> parser;
    if (cfg.framing.value() == TcpIngressFramingMode::LengthPrefixed) {
        parser = std::make_unique<Core::Net::Framing::LengthFramingParser>(Core::Net::Framing::LengthFramingConfig {
            .lengthBytes = static_cast<std::size_t>(cfg.lengthBytes.value()),
            .endianness = cfg.lengthEndian.value(),
            .lengthIncludesPrefix = cfg.lengthIncludesPrefix.value(),
            .maxFrameSize = static_cast<std::size_t>(std::max(1024, cfg.maxFrameSize.value())) });
    } else if (cfg.framing.value() == TcpIngressFramingMode::Delimiter) {
        parser = std::make_unique<Core::Net::Framing::DelimiterFramingParser>(Core::Net::Framing::DelimiterFramingConfig {
            .delimiter = cfg.delimiter.value(),
            .stripDelimiter = cfg.stripDelimiter.value() });
    } else if (cfg.framing.value() == TcpIngressFramingMode::Raw) {
        parser = std::make_unique<Core::Net::Framing::RawChunkFramingParser>();
    } else if (cfg.framing.value() == TcpIngressFramingMode::Envelope) {
        parser = std::make_unique<Core::Net::Framing::EnvelopeFramingParser>();
    } else {
        // Default to auto-sniffing
        parser = std::make_unique<Core::Net::Framing::AutoFramingParser>();
    }

    PROXY_LOG_INFO("Binding TCP network ingress on {}:{} [framing: '{}'] (egress channel: '{}')...",
        cfg.host.value(), cfg.port.value(), cfg.framing, outputChannelName);

    auto tcpChannel = std::make_unique<Core::Net::TcpInputChannel>(
        "tcp_network_ingress",
        cfg.host.value(),
        static_cast<std::uint16_t>(cfg.port.value()),
        std::move(parser),
        static_cast<std::size_t>(cfg.bufferSize.value()));

    if (!tcpChannel->isListening()) {
        PROXY_LOG_ERROR("Failed to bind TCP network ingress on port {}", cfg.port.value());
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

    auto res = tryForwardTo(outputChannel(), message);
    if (res.isErr()) {
        PROXY_LOG_WARN("Failed to forward TCP frame to '{}'", outputChannelName);
        return res.unwrapErr();
    }
    return res.unwrap();
}

void TcpIngressHandler::onBatchReceived(
    std::string_view channelName,
    Common::Compat::span<const Backend::MessageView> messages,
    Common::Compat::span<Backend::MessageResult> outResults)
{
    const auto count = std::min(messages.size(), outResults.size());
    if (count == 0) {
        return;
    }

    const auto outputChannelName = outputChannel().name();
    PROXY_LOG_DEBUG("Received batch of {} TCP frame(s) on '{}'. Forwarding to '{}'...",
        count, channelName, outputChannelName);

    const std::size_t sent = forwardBatchTo(outputChannel(), messages.subspan(0, count), outResults);
    if (sent < count) {
        PROXY_LOG_WARN("Failed to forward {}/{} TCP frame(s) to '{}'", count - sent, count, outputChannelName);
    }
}

} // namespace Proxy::Handler
