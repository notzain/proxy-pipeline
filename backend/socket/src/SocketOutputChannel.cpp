#include "backend/socket/SocketOutputChannel.hpp"
#include "common/diagnostics/RateLimitedLogging.hpp"
#include "common/net/DatagramSender.hpp"
#include "common/net/SocketOps.hpp"
#include "log/Log.hpp"
#include <cerrno>
#include <cstring>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

namespace Proxy::Backend::Socket {

SocketOutputChannel::SocketOutputChannel(std::string name, std::string destHost, std::uint16_t destPort)
    : ::Backend::IOutputChannel(std::move(name))
    , m_destHost(std::move(destHost))
    , m_destPort(destPort)
{
    openSocket();
}

SocketOutputChannel::~SocketOutputChannel()
{
    closeSocket();
}

void SocketOutputChannel::closeSocket()
{
    if (m_socketFd >= 0) {
        ::close(m_socketFd);
        m_socketFd = -1;
    }
}

void SocketOutputChannel::openSocket()
{
    closeSocket();
    m_socketFd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (m_socketFd < 0) {
        PROXY_LOG_ERROR("Failed to create UDP socket: {errorMessage}", std::strerror(errno));
        return;
    }

    int sndbuf = 8 * 1024 * 1024; // 8MB send buffer for maximum throughput burst transmission
    ::setsockopt(m_socketFd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

    m_destAddr = Common::Net::SocketAddress::fromString(m_destHost, m_destPort);
    if (m_destAddr.family() == Common::Net::AddressFamily::Unknown) {
        PROXY_LOG_ERROR("Failed to resolve destination host '{destinationHost}'", m_destHost);
        closeSocket();
        return;
    }

    PROXY_LOG_INFO("Target configured for UDP {destinationHost}:{destinationPort}", m_destHost, m_destPort);

    // Connect socket to destination address to eliminate per-packet kernel route lookups
    if (Common::Net::connect(m_socketFd, m_destAddr)) {
        m_connected = true;
    } else {
        m_connected = false;
        PROXY_LOG_WARN("Failed to connect UDP socket to {destinationHost}:{destinationPort}: {errorMessage}",
            m_destHost, m_destPort, std::strerror(errno));
    }
}

bool SocketOutputChannel::send(Common::Compat::span<const std::byte> message)
{
    if (m_socketFd < 0) {
        openSocket();
        if (m_socketFd < 0) {
            return false;
        }
    }

    const ssize_t sent = Common::Net::sendConnectedDatagram(
        m_socketFd,
        m_connected,
        m_destAddr,
        message,
        true);

    if (sent < 0) {
        const auto count = m_sendFailureCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (Common::Diagnostics::shouldLogEventCount(count)) {
            PROXY_LOG_ERROR("Failed to send to {destinationHost}:{destinationPort}: {errorMessage}",
                m_destHost, m_destPort, std::strerror(errno), message.size(), count);
        }
        return false;
    }

    PROXY_LOG_DEBUG("Sent message to {destinationHost}:{destinationPort}", m_destHost, m_destPort, sent);
    return true;
}

std::size_t SocketOutputChannel::sendBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages)
{
    if (messages.empty()) {
        return 0;
    }

#if defined(__linux__)
    constexpr std::size_t maxBatch = 32;
    std::size_t totalSent = 0;
    sockaddr_storage ss { };
    const std::size_t addrLen = m_destAddr.toNative(&ss, sizeof(ss));

    for (std::size_t offset = 0; offset < messages.size(); offset += maxBatch) {
        std::size_t chunk = std::min(maxBatch, messages.size() - offset);
        struct mmsghdr msgvec[maxBatch];
        struct iovec iov[maxBatch];
        std::memset(msgvec, 0, sizeof(msgvec[0]) * chunk);

        for (std::size_t i = 0; i < chunk; ++i) {
            const auto& msg = messages[offset + i];
            iov[i].iov_base = const_cast<char*>(reinterpret_cast<const char*>(msg.data()));
            iov[i].iov_len = msg.size();

            msgvec[i].msg_hdr.msg_iov = &iov[i];
            msgvec[i].msg_hdr.msg_iovlen = 1;
            if (!m_connected.load(std::memory_order_relaxed) && addrLen > 0) {
                msgvec[i].msg_hdr.msg_name = &ss;
                msgvec[i].msg_hdr.msg_namelen = static_cast<socklen_t>(addrLen);
            }
        }

        int sentCount = ::sendmmsg(m_socketFd, msgvec, static_cast<unsigned int>(chunk), 0);
        if (sentCount > 0) {
            totalSent += static_cast<std::size_t>(sentCount);
            if (static_cast<std::size_t>(sentCount) < chunk) {
                break;
            }
        } else if (sentCount < 0 && (errno == ENOBUFS || errno == EAGAIN)) {
            // Buffer saturation under heavy burst; fallback to single retry send
            for (std::size_t i = 0; i < chunk; ++i) {
                if (send(messages[offset + i])) {
                    ++totalSent;
                }
            }
        } else {
            break;
        }
    }
    return totalSent;
#else
    std::size_t count = 0;
    for (const auto& msg : messages) {
        if (send(msg)) {
            ++count;
        }
    }
    return count;
#endif
}

} // namespace Proxy::Backend::Socket
