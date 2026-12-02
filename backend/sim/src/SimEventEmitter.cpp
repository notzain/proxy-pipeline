#include "SimEventEmitter.hpp"
#include "backend/message/MessageView.hpp"
#include "common/net/SocketAddress.hpp"
#include "common/net/SocketOps.hpp"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

namespace Proxy::Backend::Sim {

SimEventEmitter::SimEventEmitter(std::string eventHost, int eventPort)
    : m_eventHost(std::move(eventHost))
    , m_eventPort(eventPort)
    , m_eventFd(::socket(AF_INET, SOCK_DGRAM, 0))
{
}

SimEventEmitter::~SimEventEmitter()
{
    if (m_eventFd >= 0) {
        ::close(m_eventFd);
    }
}

std::string SimEventEmitter::sanitizePayload(
    Common::Compat::span<const std::byte> payload,
    std::size_t maxLen,
    bool preserveWhitespace)
{
    const std::size_t limit = std::min(payload.size(), maxLen);
    std::string out;
    out.reserve(limit);
    for (std::size_t i = 0; i < limit; ++i) {
        const char c = static_cast<char>(payload[i]);
        if (preserveWhitespace && (c == '\n' || c == '\r' || c == '\t')) {
            out += c;
        } else {
            out += (c >= 32 && c <= 126) ? c : '.';
        }
    }
    return out;
}

void SimEventEmitter::emit(
    std::string_view type,
    std::string_view source,
    std::string_view target,
    std::string_view channel,
    std::string_view status,
    Common::Compat::span<const std::byte> payload) const
{
    if (m_eventFd < 0 || m_eventHost.empty() || m_eventPort <= 0) {
        return;
    }

    Common::Compat::span<const std::byte> appPayload = payload;
    if (auto optView = ::Backend::MessageView::from(payload)) {
        appPayload = optView->payload();
    }

    const auto nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch())
                           .count();

    nlohmann::json root;
    root["timestampNs"] = nowNs;
    root["type"] = type;
    root["source"] = source;
    root["target"] = target;
    root["channel"] = channel;
    root["status"] = status;
    root["bytes"] = appPayload.size();
    root["summary"] = sanitizePayload(appPayload, 64, false);
    root["payload"] = sanitizePayload(appPayload, 2048, true);

    const std::string json = root.dump();
    const auto dest = Common::Net::SocketAddress::fromString(
        m_eventHost,
        static_cast<std::uint16_t>(m_eventPort));
    Common::Net::sendTo(m_eventFd, dest, json);
}

} // namespace Proxy::Backend::Sim
