#include "core/handler/SourceHandler.hpp"
#include "backend/IBackend.hpp"
#include "core/config/ConfigReader.hpp"
#include "log/Log.hpp"
#include <stdexcept>
#include <vector>

namespace Core::Handler {

bool SourceHandler::configureChannels(const Config::Configuration& config)
{
    auto inChannels = Config::getOr<std::vector<std::string>>(config, "input_channels", { });
    if (!inChannels.empty()) {
        PROXY_LOG_ERROR("SourceHandler must not have input channels configured in 'input_channels' (found {})",
            inChannels.size());
        return false;
    }

    auto outChannels = Config::getOr<std::vector<std::string>>(config, "output_channels", { });
    if (outChannels.size() != 1) {
        PROXY_LOG_ERROR("SourceHandler requires exactly 1 channel in 'output_channels' (found {})",
            outChannels.size());
        return false;
    }

    const auto& outName = outChannels[0];

    try {
        auto outBorrow = backend().channels().bindOutput(outName, config);
        m_outputChannel = &outBorrow.get();
    } catch (const std::exception& e) {
        PROXY_LOG_ERROR("SourceHandler failed to bind output channel '{}': {}", outName, e.what());
        return false;
    }

    return true;
}

Backend::IOutputChannel& SourceHandler::outputChannel() noexcept
{
    return *m_outputChannel;
}

} // namespace Core::Handler
