#pragma once

#include "core/handler/IHandler.hpp"
#include <chrono>
#include <cstdint>
#include <string>

namespace Proxy::Handler {

/**
 * @brief Test handler that registers an output channel and repeatedly sends a text blob with a delay.
 */
class DummySendHandler : public Core::Handler::IHandler {
public:
    explicit DummySendHandler(::Backend::IBackend& backend) noexcept
        : Core::Handler::IHandler(backend, Core::Handler::TopologySpec::source())
    {
    }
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
     * @brief Emits one message per invocation and returns the next scheduling directive.
     */
    Core::Handler::StepAction step() override;

private:
    std::string m_messageText;
    std::chrono::milliseconds m_delay { 1000 };
    std::uint64_t m_maxCount { 0 };
    std::uint64_t m_sentCount { 0 };
};

} // namespace Proxy::Handler
