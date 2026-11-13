#pragma once

#include "core/handler/IHandler.hpp"

namespace Core::Handler {

/**
 * @brief Base class for 1-to-0 sink handlers (e.g. loggers, printers, storage sinks).
 *
 * Enforces exactly 1 input channel in 'input_channels' and no channels in 'output_channels',
 * and binds the input channel to the transport backend.
 */
class SinkHandler : public IHandler {
public:
    using IHandler::IHandler;
    ~SinkHandler() override = default;

    /**
     * @brief Gets the bound primary input channel.
     */
    [[nodiscard]] Backend::IInputChannel& inputChannel() noexcept;

protected:
    /**
     * @brief Automatically binds and validates the 1-to-0 channel topology,
     * then calls onConfigure(config) for subclass-specific setup.
     */
    bool configureChannels(const Config::Configuration& config) override;

private:
    Common::Memory::ObserverPtr<Backend::IInputChannel> m_inputChannel;
};

} // namespace Core::Handler
