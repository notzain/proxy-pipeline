#pragma once

#include "common/compat/Span.hpp"
#include "core/handler/IHandler.hpp"
#include <string_view>

namespace Backend {
class IBackend;
class IOutputChannel;
} // namespace Backend

namespace Proxy::Handler {

/**
 * @brief Ingress gateway handler that receives external TCP byte streams,
 * frames them into discrete application messages, and pushes them into
 * the internal pipeline transport backend (e.g. Shared Memory, Unix Domain Sockets).
 */
class TcpIngressHandler : public Core::Handler::IHandler {
public:
    explicit TcpIngressHandler(::Backend::IBackend& backend) noexcept
        : Core::Handler::IHandler(backend, Core::Handler::TopologySpec::source())
    {
    }
    ~TcpIngressHandler() override = default;

    /**
     * @brief Configures the TCP ingress listener and binds the internal output channel.
     *
     * Reads:
     * - "ingress.host" (default: "0.0.0.0")
     * - "ingress.port" (default: 9000)
     * - "ingress.framing" (default: "auto", options: "auto", "length_prefixed", "delimiter", "raw", "envelope")
     * - "ingress.delimiter" (default: "\n")
     * - "ingress.length_bytes" (default: 4)
     * - "ingress.buffer_size" (default: 8388608 / 8MB)
     *
     * @param config Strongly-typed configuration store.
     * @return true If configuration and socket binding succeeded, false otherwise.
     */
    bool onConfigure(const Core::Config::Configuration& config) override;

    [[nodiscard]] Core::Handler::HandlerRole role() const noexcept override { return Core::Handler::HandlerRole::ExternalIngress; }
    [[nodiscard]] Core::Handler::HandlerProtocol protocol() const noexcept override { return Core::Handler::Protocols::Tcp; }

    /**
     * @brief Dispatches raw incoming framed messages directly into the backend output channel.
     */
    Backend::MessageResult onMessageReceived(std::string_view channelName, const Backend::MessageView& message) override;
    void onBatchReceived(
        std::string_view channelName,
        Common::Compat::span<const Backend::MessageView> messages,
        Common::Compat::span<Backend::MessageResult> outResults) override;
};

} // namespace Proxy::Handler
