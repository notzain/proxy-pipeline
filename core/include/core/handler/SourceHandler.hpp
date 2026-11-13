#pragma once

#include "core/handler/IHandler.hpp"

namespace Core::Handler {

/**
 * @brief Base class for 0-to-1 generator/source handlers (e.g. synthetic generators, file tailers).
 *
 * Enforces no channels in 'input_channels' and exactly 1 channel in 'output_channels',
 * and binds the output channel to the transport backend.
 */
class SourceHandler : public IHandler {
public:
    using IHandler::IHandler;
    ~SourceHandler() override = default;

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

protected:
    /**
     * @brief Automatically binds and validates the 0-to-1 channel topology,
     * then calls onConfigure(config) for subclass-specific setup.
     */
    bool configureChannels(const Config::Configuration& config) override;

private:
    Common::Memory::ObserverPtr<Backend::IOutputChannel> m_outputChannel;
};

} // namespace Core::Handler
