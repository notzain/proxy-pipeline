#include "DummyReceiveHandler.hpp"
#include "backend/IBackend.hpp"
#include "backend/message/MessageView.hpp"
#include "core/config/Configuration.hpp"
#include "log/Log.hpp"
#include <cctype>
#include <fmt/core.h>

namespace Proxy::Handler {

bool DummyReceiveHandler::onConfigure(const Core::Config::Configuration& config)
{
    const auto channelName = config.getOr<std::string>("dummy.channel", "test_channel");
    try {
        backend().channels().bindInput(channelName, config);
        return true;
    } catch (...) {
        return false;
    }
}

Backend::MessageResult DummyReceiveHandler::onMessageReceived(std::string_view channelName, const Backend::MessageView& message)
{
    auto payload = message.payload();
    std::string textFormatted;
    std::string hexFormatted;

    for (const auto b : payload) {
        const auto val = static_cast<unsigned char>(b);
        if (std::isprint(val)) {
            textFormatted += static_cast<char>(val);
        } else {
            textFormatted += fmt::format("\\x{:02x}", val);
        }
        hexFormatted += fmt::format("{:02x} ", val);
    }

    PROXY_LOG_INFO("Channel '{}' received message ({} bytes): {}", channelName, payload.size(), textFormatted);
    PROXY_LOG_DEBUG("Channel '{}' hex dump: {}", channelName, hexFormatted);
    return Backend::Consumed { };
}

} // namespace Proxy::Handler
