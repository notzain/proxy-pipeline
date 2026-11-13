#pragma once

#include "core/handler/SourceHandler.hpp"
#include <chrono>
#include <string>

namespace Proxy::Handler {

/**
 * @brief Test handler that registers an output channel and repeatedly sends a text blob with a delay.
 */
class DummySendHandler : public Core::Handler::SourceHandler {
public:
    using Core::Handler::SourceHandler::SourceHandler;
    ~DummySendHandler() override = default;

    /**
     * @brief Configures DummySendHandler.
     *
     * @param config Configuration store.
     * @return true If configuration succeeded, false otherwise.
     */
    bool onConfigure(const Core::Config::Configuration& config) override;

    [[nodiscard]] Core::Handler::HandlerRole role() const noexcept override { return Core::Handler::HandlerRole::Generator; }

    /**
     * @brief Periodic step callback executed by IHandler's event loop.
     * Checks if the delay duration has elapsed, and if so, sends the message blob to the output channel.
     */
    void step() override;

private:
    std::string m_messageText;
    std::chrono::milliseconds m_delay { 1000 };
    std::chrono::steady_clock::time_point m_lastSendTime { std::chrono::steady_clock::now() };
};

} // namespace Proxy::Handler
