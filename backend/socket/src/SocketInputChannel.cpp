#include "backend/socket/SocketInputChannel.hpp"
#include "backend/memory/PooledSocketReceive.hpp"
#include "common/net/ISocketPoller.hpp"
#include "log/Log.hpp"
#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <netinet/in.h>
#include <sys/socket.h>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace Proxy::Backend::Socket {

SocketInputChannel::SocketInputChannel(
    std::string name,
    std::string host,
    std::uint16_t port,
    std::shared_ptr<Common::Memory::BufferPool> pool)
    : ::Backend::IInputChannel(std::move(name))
    , m_host(std::move(host))
    , m_port(port)
    , m_poller(::Common::Net::createSocketPoller())
    , m_poolWindow(std::move(pool))
{
    openAndBindSocket();
}

SocketInputChannel::~SocketInputChannel()
{
    closeSocket();
}

void SocketInputChannel::closeSocket()
{
    if (m_socketFd >= 0) {
        ::close(m_socketFd);
        m_socketFd = -1;
    }
}

void SocketInputChannel::openAndBindSocket()
{
    closeSocket();

    m_socketFd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (m_socketFd < 0) {
        PROXY_LOG_ERROR("Failed to create UDP socket: {errorMessage}", std::strerror(errno));
        return;
    }

    int reuse = 1;
    ::setsockopt(m_socketFd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
#ifdef SO_REUSEPORT
    ::setsockopt(m_socketFd, SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse));
#endif

    int rcvbuf = 8 * 1024 * 1024; // 8MB receive buffer for maximum throughput burst absorption
    ::setsockopt(m_socketFd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    sockaddr_in addr { };
    addr.sin_family = AF_INET;
    addr.sin_port = htons(m_port);

    if (m_host == "0.0.0.0" || m_host.empty()) {
        addr.sin_addr.s_addr = INADDR_ANY;
    } else {
        ::inet_pton(AF_INET, m_host.c_str(), &addr.sin_addr);
    }

    if (::bind(m_socketFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        PROXY_LOG_ERROR("Failed to bind UDP socket to {host}:{port}: {errorMessage}", m_host, m_port, std::strerror(errno));
        closeSocket();
        return;
    }

    PROXY_LOG_INFO("Listening on UDP {host}:{port}", m_host, m_port);
}

BatchResult SocketInputChannel::receiveBatch(
    Common::Compat::span<::Backend::IngressFrame> frames,
    Timeout timeout)
{
    if (m_socketFd < 0) {
        openAndBindSocket();
        if (m_socketFd < 0) {
            return BatchResult::err(Common::Net::ReceiveBatchFailure { 0, Common::Net::ReceiveFailure { std::make_error_code(std::errc::bad_file_descriptor) } });
        }
    }

    return ::Backend::receivePooledSocketBatch(m_socketFd, m_poller.get(), m_poolWindow, frames, timeout);
}

} // namespace Proxy::Backend::Socket
