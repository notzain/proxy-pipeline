#include "core/handler/SinkHandler.hpp"
#include "backend/IBackend.hpp"
#include "core/config/ConfigReader.hpp"
#include "log/Log.hpp"
#include <stdexcept>
#include <vector>

namespace Core::Handler {

bool SinkHandler::configureChannels(const Config::Configuration& config)
{
    auto inChannels = Config::getOr<std::vector<std::string>>(config, "input_channels", { });
    if (inChannels.size() != 1) {
        PROXY_LOG_ERROR("SinkHandler requires exactly 1 channel in 'input_channels' (found {})",
            inChannels.size());
        return false;
    }

    auto outChannels = Config::getOr<std::vector<std::string>>(config, "output_channels", { });
    if (!outChannels.empty()) {
        PROXY_LOG_ERROR("SinkHandler must not have output channels configured in 'output_channels' (found {})",
            outChannels.size());
        return false;
    }

    const auto& inName = inChannels[0];

    try {
        auto inBorrow = backend().channels().bindInput(inName, config);
        m_inputChannel = &inBorrow.get();
    } catch (const std::exception& e) {
        PROXY_LOG_ERROR("SinkHandler failed to bind input channel '{}': {}", inName, e.what());
        return false;
    }

    return true;
}

Backend::IInputChannel& SinkHandler::inputChannel() noexcept
{
    return *m_inputChannel;
}

} // namespace Core::Handler
