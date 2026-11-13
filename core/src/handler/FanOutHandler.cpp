#include "core/handler/FanOutHandler.hpp"
#include "backend/IBackend.hpp"
#include "core/config/ConfigReader.hpp"
#include "log/Log.hpp"
#include <stdexcept>
#include <vector>

namespace Core::Handler {

bool FanOutHandler::configureChannels(const Config::Configuration& config)
{
    auto inChannels = Config::getOr<std::vector<std::string>>(config, "input_channels", { });
    if (inChannels.size() != 1) {
        PROXY_LOG_ERROR("FanOutHandler requires exactly 1 channel in 'input_channels' (found {})",
            inChannels.size());
        return false;
    }

    auto outChannels = Config::getOr<std::vector<std::string>>(config, "output_channels", { });
    if (outChannels.empty()) {
        PROXY_LOG_ERROR("FanOutHandler requires at least 1 channel in 'output_channels'");
        return false;
    }

    const auto& inName = inChannels[0];
    const auto& outNames = outChannels;

    try {
        auto inBorrow = backend().channels().bindInput(inName, config);
        m_inputChannel = &inBorrow.get();

        m_outputChannels.clear();
        for (const auto& outName : outNames) {
            auto outBorrow = backend().channels().bindOutput(outName, config);
            m_outputChannels.push_back(&outBorrow.get());
        }

        backend().channels().connect(inName, outNames);
    } catch (const std::exception& e) {
        PROXY_LOG_ERROR("FanOutHandler failed to bind channels: {}", e.what());
        return false;
    }

    return true;
}

Backend::IInputChannel& FanOutHandler::inputChannel() noexcept
{
    return *m_inputChannel;
}

const std::vector<Common::Memory::ObserverPtr<Backend::IOutputChannel>>& FanOutHandler::outputChannels() const noexcept
{
    return m_outputChannels;
}

} // namespace Core::Handler
