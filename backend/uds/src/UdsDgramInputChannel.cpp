#include "backend/uds/UdsDgramInputChannel.hpp"
#include "backend/net/PooledSocketReceive.hpp"
#include "log/Log.hpp"

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>

namespace Proxy::Backend::Uds {

UdsDgramInputChannel::UdsDgramInputChannel(
    std::string name,
    std::string socketPath,
    std::shared_ptr<Common::Memory::BufferPool> pool)
    : ::Backend::IInputChannel(std::move(name))
    , m_socketPath(std::move(socketPath))
    , m_poller(Common::Net::createSocketPoller())
    , m_poolWindow(pool ? std::move(pool) : std::make_shared<Common::Memory::BufferPool>())
{
    openAndBindSocket();
}

UdsDgramInputChannel::~UdsDgramInputChannel()
{
    closeSocket();
}

void UdsDgramInputChannel::closeSocket()
{
    if (m_socketFd >= 0) {
        ::close(m_socketFd);
        m_socketFd = -1;
    }
    if (!m_socketPath.empty()) {
        ::unlink(m_socketPath.c_str());
    }
}

void UdsDgramInputChannel::openAndBindSocket()
{
    closeSocket();

    m_socketFd = ::socket(AF_UNIX, SOCK_DGRAM, 0);
    if (m_socketFd < 0) {
        PROXY_LOG_ERROR("Failed to create UDS dgram socket: {errorMessage}", std::strerror(errno));
        return;
    }

    int rcvbuf = 8 * 1024 * 1024;
    (void)::setsockopt(m_socketFd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    if (m_socketPath.size() >= sizeof(sockaddr_un::sun_path)) {
        PROXY_LOG_ERROR("Socket path too long: '{socketPath}'", m_socketPath);
        closeSocket();
        return;
    }

    std::filesystem::path p(m_socketPath);
    if (p.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(p.parent_path(), ec);
    }

    ::unlink(m_socketPath.c_str());

    sockaddr_un addr { };
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, m_socketPath.c_str(), sizeof(addr.sun_path) - 1);

    if (::bind(m_socketFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        PROXY_LOG_ERROR("Failed to bind UDS dgram socket to '{socketPath}': {errorMessage}",
            m_socketPath, std::strerror(errno));
        closeSocket();
        return;
    }

    PROXY_LOG_INFO("Listening on UDS dgram path '{socketPath}'", m_socketPath);
}

BatchResult UdsDgramInputChannel::receiveBatch(
    Common::Compat::span<::Backend::IngressFrame> frames,
    Timeout timeout)
{
    if (m_socketFd < 0) {
        openAndBindSocket();
        if (m_socketFd < 0) {
            return BatchResult::err(Common::Net::ReceiveBatchFailure {
                0,
                Common::Net::ReceiveFailure { std::make_error_code(std::errc::bad_file_descriptor) } });
        }
    }

    return ::Backend::receivePooledSocketBatch(m_socketFd, m_poller.get(), m_poolWindow, frames, timeout);
}

} // namespace Proxy::Backend::Uds
