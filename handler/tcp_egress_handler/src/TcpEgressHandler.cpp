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
    : Core::Handler::IHandler(backend, Core::Handler::TopologySpec::sink())
{
}

TcpEgressHandler::~TcpEgressHandler() = default;

bool TcpEgressHandler::onConfigure(const Core::Config::Configuration& config)
{
    if (!config.loadInto(m_config, "egress")) {
        PROXY_LOG_ERROR("TcpEgressHandler: Configuration loading failed due to invalid parameter types");
        return false;
    }

    const auto framingMode = m_config.framing;
    if (framingMode == TcpEgressFramingMode::LengthPrefixed) {
        m_encoder = std::make_unique<Core::Net::Framing::LengthFramingEncoder>(Core::Net::Framing::LengthFramingConfig {
            .lengthBytes = static_cast<std::size_t>(m_config.lengthBytes),
            .endianness = m_config.lengthEndian,
            .lengthIncludesPrefix = m_config.lengthIncludesPrefix });
    } else if (framingMode == TcpEgressFramingMode::Delimiter) {
        m_encoder = std::make_unique<Core::Net::Framing::DelimiterFramingEncoder>(Core::Net::Framing::DelimiterFramingConfig {
            .delimiter = m_config.delimiter });
    } else if (framingMode == TcpEgressFramingMode::Envelope) {
        m_encoder = std::make_unique<Core::Net::Framing::EnvelopeFramingEncoder>();
    } else {
        // "preserve" or "raw": identity encoder for transparent indistinguishable output
        m_encoder = std::make_unique<Core::Net::Framing::RawChunkFramingEncoder>();
    }

    PROXY_LOG_INFO("TcpEgressHandler: Initializing TCP egress channel on '{}:{}' [framing: '{}']",
        m_config.destHost, m_config.destPort, framingMode);

    m_tcpOut = std::make_unique<Core::Net::TcpOutputChannel>(
        "tcp_network_egress",
        m_config.destHost,
        static_cast<std::uint16_t>(m_config.destPort),
        std::move(m_encoder),
        static_cast<std::size_t>(m_config.bufferSize));

    return true;
}

Backend::MessageResult TcpEgressHandler::onMessageReceived(std::string_view channelName, const Backend::MessageView& message)
{
    if (!m_tcpOut) {
        return Backend::Dropped { .reason = "TCP output channel not initialized", .errorCode = 500 };
    }

    auto payload = message.payload();

    PROXY_LOG_DEBUG("TcpEgressHandler: Channel '{}': Emitting {} payload bytes to {}:{}",
        channelName, payload.size(), m_config.destHost, m_config.destPort);

    if (!m_tcpOut->send(payload)) {
        PROXY_LOG_WARN("TcpEgressHandler: Failed to transmit TCP payload to {}:{}",
            m_config.destHost, m_config.destPort);
        return Backend::Dropped { .reason = "Failed to transmit TCP payload", .errorCode = 502 };
    }

    return Backend::Consumed { };
}

void TcpEgressHandler::onBatchReceived(
    std::string_view channelName,
    Common::Compat::span<const Backend::MessageView> messages,
    Common::Compat::span<Backend::MessageResult> outResults)
{
    const auto count = std::min(messages.size(), outResults.size());
    if (count == 0) {
        return;
    }
    if (!m_tcpOut) {
        for (std::size_t i = 0; i < count; ++i) {
            outResults[i] = Backend::Dropped { .reason = "TCP output channel not initialized", .errorCode = 500 };
        }
        return;
    }

    PROXY_LOG_DEBUG("TcpEgressHandler: Channel '{}': Emitting batch of {} messages to {}:{}",
        channelName, count, m_config.destHost, m_config.destPort);

    bool failed = false;
    for (std::size_t i = 0; i < count; ++i) {
        if (failed) {
            outResults[i] = Backend::Dropped { .reason = "Batch aborted after TCP send failure", .errorCode = 502 };
            continue;
        }
        if (m_tcpOut->send(messages[i].payload())) {
            outResults[i] = Backend::Consumed { };
        } else {
            PROXY_LOG_WARN("TcpEgressHandler: Batch transmit encountered send failure at index {}", i);
            outResults[i] = Backend::Dropped { .reason = "Failed to transmit TCP payload", .errorCode = 502 };
            failed = true;
        }
    }
}

} // namespace Proxy::Handler
