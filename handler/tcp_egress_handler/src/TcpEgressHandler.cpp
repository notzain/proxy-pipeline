#include "TcpEgressHandler.hpp"
#include "TcpEgressConfig.hpp"
#include "backend/IBackend.hpp"
#include "backend/channel/IInputChannel.hpp"
#include "backend/message/MessageView.hpp"
#include "core/config/Configuration.hpp"
#include "core/net/TcpOutputChannel.hpp"
#include "core/net/framing/DelimiterFramingEncoder.hpp"
#include "core/net/framing/EnvelopeFramingEncoder.hpp"
#include "core/net/framing/LengthFramingEncoder.hpp"
#include "core/net/framing/RawChunkFramingEncoder.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <utility>

namespace Proxy::Handler {

TcpEgressHandler::TcpEgressHandler(::Backend::IBackend& backend)
    : Core::Handler::SinkHandler(backend)
{
}

TcpEgressHandler::~TcpEgressHandler() = default;

bool TcpEgressHandler::onConfigure(const Core::Config::Configuration& config)
{
    if (!m_config.load(config)) {
        PROXY_LOG_ERROR("TcpEgressHandler: Configuration loading failed due to invalid parameter types");
        return false;
    }

    const auto& framingMode = m_config.framing.value();
    if (framingMode == "length_prefixed") {
        auto endianness = (m_config.lengthEndian.value() == "little")
            ? Core::Net::Framing::Endianness::Little
            : Core::Net::Framing::Endianness::Big;

        m_encoder = std::make_unique<Core::Net::Framing::LengthFramingEncoder>(Core::Net::Framing::LengthFramingConfig {
            .lengthBytes = static_cast<std::size_t>(m_config.lengthBytes.value()),
            .endianness = endianness,
            .lengthIncludesPrefix = m_config.lengthIncludesPrefix.value() });
    } else if (framingMode == "delimiter") {
        m_encoder = std::make_unique<Core::Net::Framing::DelimiterFramingEncoder>(Core::Net::Framing::DelimiterFramingConfig {
            .delimiter = m_config.delimiter.value() });
    } else if (framingMode == "envelope") {
        m_encoder = std::make_unique<Core::Net::Framing::EnvelopeFramingEncoder>();
    } else {
        // "preserve" or "raw": identity encoder for transparent indistinguishable output
        m_encoder = std::make_unique<Core::Net::Framing::RawChunkFramingEncoder>();
    }

    PROXY_LOG_INFO("TcpEgressHandler: Initializing TCP egress channel on '{}:{}' [framing: '{}']",
        m_config.destHost.value(), m_config.destPort.value(), framingMode);

    m_tcpOut = std::make_unique<Core::Net::TcpOutputChannel>(
        "tcp_network_egress",
        m_config.destHost.value(),
        static_cast<std::uint16_t>(m_config.destPort.value()),
        std::move(m_encoder),
        static_cast<std::size_t>(m_config.bufferSize.value()));

    return true;
}

Backend::MessageResult TcpEgressHandler::onMessageReceived(std::string_view channelName, const Backend::MessageView& message)
{
    if (!m_tcpOut) {
        return Backend::Consumed { };
    }

    auto payload = message.payload();

    PROXY_LOG_DEBUG("TcpEgressHandler: Channel '{}': Emitting {} payload bytes to {}:{}",
        channelName, payload.size(), m_config.destHost.value(), m_config.destPort.value());

    if (!m_tcpOut->send(payload)) {
        PROXY_LOG_WARN("TcpEgressHandler: Failed to transmit TCP payload to {}:{}",
            m_config.destHost.value(), m_config.destPort.value());
    }

    return Backend::Consumed { };
}

void TcpEgressHandler::onBatchReceived(
    std::string_view channelName,
    Common::Compat::span<const Backend::MessageView> messages,
    Common::Compat::span<Backend::MessageResult> outResults)
{
    const auto count = std::min(messages.size(), outResults.size());
    for (std::size_t i = 0; i < count; ++i) {
        outResults[i] = Backend::Consumed { };
    }
    if (!m_tcpOut || messages.empty()) {
        return;
    }

    PROXY_LOG_DEBUG("TcpEgressHandler: Channel '{}': Emitting batch of {} messages to {}:{}",
        channelName, messages.size(), m_config.destHost.value(), m_config.destPort.value());

    for (const auto& msg : messages) {
        if (!m_tcpOut->send(msg.payload())) {
            PROXY_LOG_WARN("TcpEgressHandler: Batch transmit encountered send failure");
            break;
        }
    }
}

} // namespace Proxy::Handler
