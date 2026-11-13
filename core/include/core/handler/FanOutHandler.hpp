#pragma once

#include "core/handler/IHandler.hpp"
#include <vector>

namespace Core::Handler {

/**
 * @brief Base class for 1-to-N fan-out handlers (e.g. splitters, broadcasters, scatterers).
 *
 * Enforces exactly 1 input channel in 'input_channels' and at least 1 output channel
 * in 'output_channels', binds them to the transport backend, and wires backpressure.
 */
class FanOutHandler : public IHandler {
public:
    using IHandler::IHandler;
    ~FanOutHandler() override = default;

    /**
     * @brief Gets the bound primary input channel.
     */
    [[nodiscard]] Backend::IInputChannel& inputChannel() noexcept;

    /**
     * @brief Gets all bound output channels.
     */
    [[nodiscard]] const std::vector<Common::Memory::ObserverPtr<Backend::IOutputChannel>>& outputChannels() const noexcept;

protected:
    /**
     * @brief Automatically binds and validates the 1-to-N channel topology,
     * then calls onConfigure(config) for subclass-specific setup.
     */
    bool configureChannels(const Config::Configuration& config) override;

private:
    Common::Memory::ObserverPtr<Backend::IInputChannel> m_inputChannel;
    std::vector<Common::Memory::ObserverPtr<Backend::IOutputChannel>> m_outputChannels;
};

} // namespace Core::Handler
