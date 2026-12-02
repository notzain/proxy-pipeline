#include "SimOutputChannel.hpp"
#include <cstring>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace Proxy::Backend::Sim {

SimOutputChannel::SimOutputChannel(
    std::string channelName,
    std::string destSocketPath,
    std::string eventHost,
    int eventPort,
    std::string handlerName)
    : ::Backend::IOutputChannel(channelName)
    , m_channelName(std::move(channelName))
    , m_destSocketPath(std::move(destSocketPath))
    , m_handlerName(std::move(handlerName))
    , m_eventEmitter(std::move(eventHost), eventPort)
{
    m_clientFd = ::socket(AF_UNIX, SOCK_DGRAM, 0);
}

SimOutputChannel::~SimOutputChannel()
{
    if (m_clientFd >= 0) {
        ::close(m_clientFd);
    }
}

bool SimOutputChannel::send(Common::Compat::span<const std::byte> message)
{
    if (m_clientFd < 0 || m_destSocketPath.empty()) {
        return false;
    }

    sockaddr_un addr { };
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, m_destSocketPath.c_str(), sizeof(addr.sun_path) - 1);

    ssize_t sent = ::sendto(
        m_clientFd,
        message.data(),
        message.size(),
        0,
        reinterpret_cast<const sockaddr*>(&addr),
        sizeof(addr));

    bool ok = (sent == static_cast<ssize_t>(message.size()));
    m_eventEmitter.emit("egress", m_handlerName, m_channelName, m_channelName, ok ? "sent" : "send_failed", message);
    return ok;
}

std::size_t SimOutputChannel::sendBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages)
{
    std::size_t sentCount = 0;
    for (const auto& msg : messages) {
        if (send(msg)) {
            sentCount++;
        }
    }
    return sentCount;
}

} // namespace Proxy::Backend::Sim
