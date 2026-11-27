#include "core/net/TcpOutputChannel.hpp"
#include "common/net/SocketAddress.hpp"
#include "common/net/SocketOps.hpp"
#include "log/Log.hpp"
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

namespace Core::Net {

TcpOutputChannel::TcpOutputChannel(
    std::string name,
    std::string host,
    std::uint16_t port,
    std::unique_ptr<Framing::IFramingEncoder> encoder,
    std::size_t sendBufferSize)
    : ::Backend::IOutputChannel(std::move(name))
    , m_host(std::move(host))
    , m_port(port)
    , m_sendBufferSize(sendBufferSize)
    , m_encoder(std::move(encoder))
{
}

TcpOutputChannel::~TcpOutputChannel() = default;

TcpOutputChannel::TcpOutputChannel(TcpOutputChannel&&) noexcept = default;
TcpOutputChannel& TcpOutputChannel::operator=(TcpOutputChannel&&) noexcept = default;

bool TcpOutputChannel::ensureConnected()
{
    if (m_socketFd.isValid()) {
        return true;
    }

    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        PROXY_LOG_ERROR("TcpOutputChannel: Failed to create socket: {}", std::strerror(errno));
        return false;
    }
    m_socketFd.reset(fd);

    int nodelay = 1;
    ::setsockopt(m_socketFd.get(), IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

    int sndBuf = static_cast<int>(m_sendBufferSize);
    ::setsockopt(m_socketFd.get(), SOL_SOCKET, SO_SNDBUF, &sndBuf, sizeof(sndBuf));

    const auto destAddr = Common::Net::SocketAddress::fromString(m_host, m_port);
    if (destAddr.family() == Common::Net::AddressFamily::Unknown) {
        PROXY_LOG_ERROR("TcpOutputChannel: Invalid destination address: {}", m_host);
        m_socketFd.reset();
        return false;
    }

    if (!Common::Net::connect(m_socketFd.get(), destAddr)) {
        PROXY_LOG_WARN("TcpOutputChannel: Failed to connect to {}:{}: {}", m_host, m_port, std::strerror(errno));
        m_socketFd.reset();
        return false;
    }

    PROXY_LOG_DEBUG("TcpOutputChannel: Connected to {}:{}", m_host, m_port);
    return true;
}

bool TcpOutputChannel::send(Common::Compat::span<const std::byte> message)
{
    if (!ensureConnected()) {
        return false;
    }

    std::vector<std::byte> encoded;
    const std::byte* dataPtr = nullptr;
    std::size_t totalBytes = 0;

    if (m_encoder) {
        encoded = m_encoder->encode(message);
        dataPtr = encoded.data();
        totalBytes = encoded.size();
    } else {
        dataPtr = message.data();
        totalBytes = message.size();
    }

    std::size_t written = 0;
    while (written < totalBytes) {
        ssize_t ret = ::send(m_socketFd.get(), dataPtr + written, totalBytes - written, 0);
        if (ret < 0) {
            PROXY_LOG_WARN("TcpOutputChannel: send() failed on {}:{}: {}", m_host, m_port, std::strerror(errno));
            m_socketFd.reset();
            return false;
        }
        written += static_cast<std::size_t>(ret);
    }

    return true;
}

std::size_t TcpOutputChannel::sendBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages)
{
    std::size_t sent = 0;
    for (const auto& msg : messages) {
        if (!send(msg)) {
            break;
        }
        ++sent;
    }
    return sent;
}

int TcpOutputChannel::getNativeSocket() const noexcept
{
    return m_socketFd.get();
}

const std::string& TcpOutputChannel::getHost() const noexcept
{
    return m_host;
}

std::uint16_t TcpOutputChannel::getPort() const noexcept
{
    return m_port;
}

bool TcpOutputChannel::isConnected() const noexcept
{
    return m_socketFd.isValid();
}

} // namespace Core::Net
