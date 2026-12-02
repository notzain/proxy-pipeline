#include "DummyReceiveHandler.hpp"
#include "backend/IBackend.hpp"
#include "backend/message/MessageView.hpp"
#include "core/config/Configuration.hpp"
#include "log/Log.hpp"
#include <cctype>
#include <fmt/core.h>

namespace Proxy::Handler {

Backend::MessageResult DummyReceiveHandler::onMessageReceived(std::string_view channelName, const Backend::MessageView& message)
{
    auto payload = message.payload();
    std::string textFormatted;
    textFormatted.reserve(payload.size());

    const bool logDebug = Proxy::Log::shouldLog(Proxy::Log::Level::Debug);
    std::string hexFormatted;
    if (logDebug) {
        hexFormatted.reserve(payload.size() * 3);
    }

    for (const auto b : payload) {
        const auto val = static_cast<unsigned char>(b);
        if (std::isprint(val)) {
            textFormatted += static_cast<char>(val);
        } else {
            textFormatted += fmt::format("\\x{:02x}", val);
        }
        if (logDebug) {
            hexFormatted += fmt::format("{:02x} ", val);
        }
    }

    PROXY_LOG_INFO("Channel '{}' received message ({} bytes): {}", channelName, payload.size(), textFormatted);
    if (logDebug) {
        PROXY_LOG_DEBUG("Channel '{}' hex dump: {}", channelName, hexFormatted);
    }
    return Backend::Consumed { };
}

} // namespace Proxy::Handler
