#include "core/net/TcpOutputChannel.hpp"
#include "common/net/SocketAddress.hpp"
#include "common/net/SocketOps.hpp"
#include "log/Log.hpp"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

namespace Core::Net {

namespace {
    constexpr int kConnectTimeoutMs = 5000;
    constexpr int kSendTimeoutSec = 5;

    bool connectWithTimeout(int fd, const Common::Net::SocketAddress& destAddr, int timeoutMs)
    {
        const int origFlags = ::fcntl(fd, F_GETFL, 0);
        if (origFlags < 0) {
            return false;
        }
        if (::fcntl(fd, F_SETFL, origFlags | O_NONBLOCK) < 0) {
            return false;
        }

        auto restoreFlags = [&]() {
            (void)::fcntl(fd, F_SETFL, origFlags);
        };

        if (Common::Net::connect(fd, destAddr)) {
            restoreFlags();
            return true;
        }
        if (errno != EINPROGRESS) {
            const int savedErrno = errno;
            restoreFlags();
            errno = savedErrno;
            return false;
        }

        struct pollfd pfd { };
        pfd.fd = fd;
        pfd.events = POLLOUT;

        int pollRes = -1;
        do {
            pollRes = ::poll(&pfd, 1, timeoutMs);
        } while (pollRes < 0 && errno == EINTR);

        if (pollRes <= 0) {
            const int savedErrno = (pollRes == 0) ? ETIMEDOUT : errno;
            restoreFlags();
            errno = savedErrno;
            return false;
        }

        int soError = 0;
        socklen_t errLen = sizeof(soError);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soError, &errLen) < 0) {
            const int savedErrno = errno;
            restoreFlags();
            errno = savedErrno;
            return false;
        }

        restoreFlags();
        if (soError != 0) {
            errno = soError;
            return false;
        }
        return true;
    }
} // namespace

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
    , m_mutex(std::make_unique<std::mutex>())
{
}

TcpOutputChannel::~TcpOutputChannel() = default;

TcpOutputChannel::TcpOutputChannel(TcpOutputChannel&&) noexcept = default;
TcpOutputChannel& TcpOutputChannel::operator=(TcpOutputChannel&&) noexcept = default;

bool TcpOutputChannel::ensureConnectedLocked()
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

#if defined(SO_NOSIGPIPE)
    int noSigPipe = 1;
    ::setsockopt(m_socketFd.get(), SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, sizeof(noSigPipe));
#endif

    struct timeval sndTimeout { };
    sndTimeout.tv_sec = kSendTimeoutSec;
    sndTimeout.tv_usec = 0;
    ::setsockopt(m_socketFd.get(), SOL_SOCKET, SO_SNDTIMEO, &sndTimeout, sizeof(sndTimeout));

    int sndBuf = static_cast<int>(m_sendBufferSize);
    ::setsockopt(m_socketFd.get(), SOL_SOCKET, SO_SNDBUF, &sndBuf, sizeof(sndBuf));

    const auto destAddr = Common::Net::SocketAddress::fromString(m_host, m_port);
    if (destAddr.family() == Common::Net::AddressFamily::Unknown) {
        PROXY_LOG_ERROR("TcpOutputChannel: Invalid destination address: {}", m_host);
        m_socketFd.reset();
        return false;
    }

    if (!connectWithTimeout(m_socketFd.get(), destAddr, kConnectTimeoutMs)) {
        PROXY_LOG_WARN("TcpOutputChannel: Failed to connect to {}:{}: {}", m_host, m_port, std::strerror(errno));
        m_socketFd.reset();
        return false;
    }

    PROXY_LOG_DEBUG("TcpOutputChannel: Connected to {}:{}", m_host, m_port);
    return true;
}

bool TcpOutputChannel::sendAllLocked(const std::byte* dataPtr, std::size_t totalBytes, bool& brokenPipe)
{
    brokenPipe = false;
    std::size_t written = 0;
#if defined(MSG_NOSIGNAL)
    constexpr int sendFlags = MSG_NOSIGNAL;
#else
    constexpr int sendFlags = 0;
#endif
    while (written < totalBytes) {
        ssize_t ret = ::send(m_socketFd.get(), dataPtr + written, totalBytes - written, sendFlags);
        if (ret < 0) {
            if (errno == EINTR) {
                continue;
            }
            brokenPipe = (written == 0 && (errno == EPIPE || errno == ECONNRESET));
            PROXY_LOG_WARN("TcpOutputChannel: send() failed on {}:{}: {}", m_host, m_port, std::strerror(errno));
            m_socketFd.reset();
            return false;
        }
        if (ret == 0) {
            PROXY_LOG_WARN("TcpOutputChannel: send() returned 0 on {}:{}", m_host, m_port);
            m_socketFd.reset();
            return false;
        }
        written += static_cast<std::size_t>(ret);
    }
    return true;
}

bool TcpOutputChannel::send(Common::Compat::span<const std::byte> message)
{
    std::lock_guard lock(*m_mutex);
    if (!ensureConnectedLocked()) {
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

    bool brokenPipe = false;
    if (sendAllLocked(dataPtr, totalBytes, brokenPipe)) {
        return true;
    }

    // Reconnect and retry once if a stale keep-alive connection broke before any bytes were sent.
    if (brokenPipe && ensureConnectedLocked()) {
        return sendAllLocked(dataPtr, totalBytes, brokenPipe);
    }
    return false;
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
    std::lock_guard lock(*m_mutex);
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
    std::lock_guard lock(*m_mutex);
    return m_socketFd.isValid();
}

} // namespace Core::Net
