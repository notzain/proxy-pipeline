#include "core/handler/PipelineHandler.hpp"
#include "backend/IBackend.hpp"
#include "log/Log.hpp"
#include <stdexcept>
#include <vector>

namespace Core::Handler {

bool PipelineHandler::configureChannels(const Config::Configuration& config)
{
    auto inChannels = config.getOr<std::vector<std::string>>("input_channels", { });
    if (inChannels.size() != 1) {
        PROXY_LOG_ERROR("PipelineHandler requires exactly 1 channel in 'input_channels' (found {})",
            inChannels.size());
        return false;
    }

    auto outChannels = config.getOr<std::vector<std::string>>("output_channels", { });
    if (outChannels.size() != 1) {
        PROXY_LOG_ERROR("PipelineHandler requires exactly 1 channel in 'output_channels' (found {})",
            outChannels.size());
        return false;
    }

    const auto& inName = inChannels[0];
    const auto& outName = outChannels[0];

    try {
        auto inBorrow = backend().channels().bindInput(inName, config);
        auto outBorrow = backend().channels().bindOutput(outName, config);
        backend().channels().connect(inName, outName);

        m_inputChannel = &inBorrow.get();
        m_outputChannel = &outBorrow.get();
    } catch (const std::exception& e) {
        PROXY_LOG_ERROR("PipelineHandler failed to bind channels '{}' -> '{}': {}", inName, outName, e.what());
        return false;
    }

    return true;
}

Backend::IInputChannel& PipelineHandler::inputChannel() noexcept
{
    return *m_inputChannel;
}

Backend::IOutputChannel& PipelineHandler::outputChannel() noexcept
{
    return *m_outputChannel;
}

bool PipelineHandler::hasOutputChannel() const noexcept
{
    return m_outputChannel != nullptr;
}

void PipelineHandler::setOutputChannel(Common::Memory::ObserverPtr<Backend::IOutputChannel> channel) noexcept
{
    m_outputChannel = channel;
}

} // namespace Core::Handler
