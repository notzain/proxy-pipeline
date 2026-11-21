#pragma once

#include "core/handler/IHandler.hpp"

namespace Core::Handler {

/**
 * @brief Base class for 1-to-1 pipeline handlers (e.g. validators, transformers, filters).
 *
 * Enforces exactly 1 input channel in 'input_channels' and exactly 1 output channel
 * in 'output_channels', binds them to the transport backend, and wires backpressure.
 */
class PipelineHandler : public IHandler {
public:
    using IHandler::IHandler;
    ~PipelineHandler() override = default;

    /**
     * @brief Gets the bound primary input channel.
     */
    [[nodiscard]] Backend::IInputChannel& inputChannel() noexcept;

    /**
     * @brief Gets the bound primary output channel.
     */
    [[nodiscard]] Backend::IOutputChannel& outputChannel() noexcept;

    /**
     * @brief Returns true if an output channel is currently bound.
     */
    [[nodiscard]] bool hasOutputChannel() const noexcept;

    /**
     * @brief Manually sets or overrides the output channel (e.g. for testing).
     */
    void setOutputChannel(Common::Memory::ObserverPtr<Backend::IOutputChannel> channel) noexcept;

protected:
    /**
     * @brief Automatically binds and validates the 1-to-1 channel topology,
     * then calls onConfigure(config) for subclass-specific setup.
     */
    bool configureChannels(const Config::Configuration& config) override;

private:
    Common::Memory::ObserverPtr<Backend::IInputChannel> m_inputChannel;
    Common::Memory::ObserverPtr<Backend::IOutputChannel> m_outputChannel;
};

} // namespace Core::Handler
