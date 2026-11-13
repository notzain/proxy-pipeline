#pragma once

#include "core/handler/IHandler.hpp"
#include <vector>

namespace Core::Handler {

/**
 * @brief Base class for N-to-1 fan-in handlers (e.g. mergers, aggregators, gatherers).
 *
 * Enforces at least 1 input channel in 'input_channels' and exactly 1 output channel
 * in 'output_channels', binds them to the transport backend, and wires backpressure.
 */
class FanInHandler : public IHandler {
public:
    using IHandler::IHandler;
    ~FanInHandler() override = default;

    /**
     * @brief Gets the bound primary output channel.
     */
    [[nodiscard]] Backend::IOutputChannel& outputChannel() noexcept;

    /**
     * @brief Manually sets or overrides the output channel (e.g. for testing).
     */
    void setOutputChannel(Common::Memory::ObserverPtr<Backend::IOutputChannel> channel) noexcept
    {
        m_outputChannel = channel;
    }

    /**
     * @brief Gets all bound input channels.
     */
    [[nodiscard]] const std::vector<Common::Memory::ObserverPtr<Backend::IInputChannel>>& inputChannels() const noexcept;

protected:
    /**
     * @brief Automatically binds and validates the N-to-1 channel topology,
     * then calls onConfigure(config) for subclass-specific setup.
     */
    bool configureChannels(const Config::Configuration& config) override;

private:
    Common::Memory::ObserverPtr<Backend::IOutputChannel> m_outputChannel;
    std::vector<Common::Memory::ObserverPtr<Backend::IInputChannel>> m_inputChannels;
};

} // namespace Core::Handler
