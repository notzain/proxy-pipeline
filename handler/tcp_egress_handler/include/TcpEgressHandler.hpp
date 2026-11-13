#pragma once

#include "TcpEgressConfig.hpp"
#include "common/compat/Span.hpp"
#include "core/handler/SinkHandler.hpp"
#include <memory>
#include <string_view>

namespace Backend {
class IBackend;
class IInputChannel;
class MessageView;
} // namespace Backend

namespace Core::Net {
class TcpOutputChannel;
namespace Framing {
    class IFramingEncoder;
}
} // namespace Core::Net

namespace Proxy::Handler {

/**
 * @brief Egress transport gateway handler that transmits internal pipeline messages
 * outwards over an external TCP connection with bit-for-bit indistinguishable wire framing.
 *
 * Capabilities:
 * - "preserve" (Default): Emits the original application payload with exact framing.
 * - "length_prefixed": Enforces length prefix on outbound wire.
 * - "delimiter": Appends wire delimiter (e.g. \r\n or \n).
 * - "raw": Raw streaming chunk passthrough.
 * - "envelope": Emits native Backend::EnvelopeHeader for Proxy-to-Proxy WAN bridges.
 */
class TcpEgressHandler : public Core::Handler::SinkHandler {
public:
    explicit TcpEgressHandler(::Backend::IBackend& backend);
    ~TcpEgressHandler() override;

    bool onConfigure(const Core::Config::Configuration& config) override;

    [[nodiscard]] Core::Handler::HandlerRole role() const noexcept override { return Core::Handler::HandlerRole::ExternalEgress; }
    [[nodiscard]] Core::Handler::HandlerProtocol protocol() const noexcept override { return Core::Handler::Protocols::Tcp; }

    Backend::MessageResult onMessageReceived(std::string_view channelName, const Backend::MessageView& message) override;
    void onBatchReceived(
        std::string_view channelName,
        Common::Compat::span<const Backend::MessageView> messages,
        Common::Compat::span<Backend::MessageResult> outResults) override;

    [[nodiscard]] const TcpEgressConfig& config() const noexcept { return m_config; }

private:
    std::unique_ptr<Core::Net::TcpOutputChannel> m_tcpOut;
    std::unique_ptr<Core::Net::Framing::IFramingEncoder> m_encoder;
    TcpEgressConfig m_config;
};

} // namespace Proxy::Handler
