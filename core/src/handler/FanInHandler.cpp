#include "core/handler/FanInHandler.hpp"
#include "backend/IBackend.hpp"
#include "core/config/ConfigReader.hpp"
#include "log/Log.hpp"
#include <stdexcept>
#include <vector>

namespace Core::Handler {

bool FanInHandler::configureChannels(const Config::Configuration& config)
{
    auto inChannels = Config::getOr<std::vector<std::string>>(config, "input_channels", { });
    if (inChannels.empty()) {
        PROXY_LOG_ERROR("FanInHandler requires at least 1 channel in 'input_channels'");
        return false;
    }

    auto outChannels = Config::getOr<std::vector<std::string>>(config, "output_channels", { });
    if (outChannels.size() != 1) {
        PROXY_LOG_ERROR("FanInHandler requires exactly 1 channel in 'output_channels' (found {})",
            outChannels.size());
        return false;
    }

    const auto& inNames = inChannels;
    const auto& outName = outChannels[0];

    try {
        auto outBorrow = backend().channels().bindOutput(outName, config);
        m_outputChannel = &outBorrow.get();

        m_inputChannels.clear();
        for (const auto& inName : inNames) {
            auto inBorrow = backend().channels().bindInput(inName, config);
            m_inputChannels.push_back(&inBorrow.get());
        }

        backend().channels().connect(inNames, outName);
    } catch (const std::exception& e) {
        PROXY_LOG_ERROR("FanInHandler failed to bind channels: {}", e.what());
        return false;
    }

    return true;
}

const std::vector<Common::Memory::ObserverPtr<Backend::IInputChannel>>& FanInHandler::inputChannels() const noexcept
{
    return m_inputChannels;
}

Backend::IOutputChannel& FanInHandler::outputChannel() noexcept
{
    return *m_outputChannel;
}

} // namespace Core::Handler
