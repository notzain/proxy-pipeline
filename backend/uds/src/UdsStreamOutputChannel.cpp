#include "backend/uds/UdsStreamOutputChannel.hpp"
#include "backend/uds/UdsStreamHeader.hpp"
#include "log/Log.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <limits>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>

namespace Proxy::Backend::Uds {

namespace {

    constexpr int kSendBufferBytes = 8 * 1024 * 1024;

    bool writeAllIov(int fd, iovec* iovs, int iovCount) noexcept
    {
        int idx = 0;
        while (idx < iovCount) {
            if (iovs[idx].iov_len == 0) {
                ++idx;
                continue;
            }
#if defined(__linux__)
            msghdr msg { };
            msg.msg_iov = &iovs[idx];
            msg.msg_iovlen = static_cast<std::size_t>(iovCount - idx);
            const ssize_t n = ::sendmsg(fd, &msg, MSG_NOSIGNAL);
#else
            const ssize_t n = ::writev(fd, &iovs[idx], iovCount - idx);
#endif
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return false;
            }
            if (n == 0) {
                errno = EPIPE;
                return false;
            }
            std::size_t remaining = static_cast<std::size_t>(n);
            while (idx < iovCount && remaining > 0) {
                if (remaining < iovs[idx].iov_len) {
                    iovs[idx].iov_base = static_cast<char*>(iovs[idx].iov_base) + remaining;
                    iovs[idx].iov_len -= remaining;
                    remaining = 0;
                } else {
                    remaining -= iovs[idx].iov_len;
                    ++idx;
                }
            }
        }
        return true;
    }

} // namespace

UdsStreamOutputChannel::UdsStreamOutputChannel(std::string name, std::string destPath)
    : ::Backend::IOutputChannel(std::move(name))
    , m_destPath(std::move(destPath))
{
    std::memset(&m_destAddr, 0, sizeof(m_destAddr));
    m_destAddr.sun_family = AF_UNIX;
    if (m_destPath.size() < sizeof(sockaddr_un::sun_path)) {
        std::strncpy(m_destAddr.sun_path, m_destPath.c_str(), sizeof(m_destAddr.sun_path) - 1);
    }

    std::lock_guard<std::mutex> lock(m_sendMutex);
    (void)openAndConnectLocked();
}

UdsStreamOutputChannel::~UdsStreamOutputChannel()
{
    std::lock_guard<std::mutex> lock(m_sendMutex);
    closeSocketLocked();
}

void UdsStreamOutputChannel::closeSocketLocked() noexcept
{
    m_connected.store(false, std::memory_order_release);
    if (m_socketFd >= 0) {
        ::close(m_socketFd);
        m_socketFd = -1;
    }
}

bool UdsStreamOutputChannel::openAndConnectLocked()
{
    closeSocketLocked();

    if (m_destPath.size() >= sizeof(sockaddr_un::sun_path)) {
        PROXY_LOG_ERROR("Destination path too long: '{destinationPath}'", m_destPath);
        return false;
    }

    m_socketFd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (m_socketFd < 0) {
        PROXY_LOG_ERROR("Failed to create UDS stream socket: {errorMessage}", std::strerror(errno));
        return false;
    }

    int sndbuf = kSendBufferBytes;
    (void)::setsockopt(m_socketFd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
#if defined(SO_NOSIGPIPE)
    int noSigPipe = 1;
    (void)::setsockopt(m_socketFd, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, sizeof(noSigPipe));
#endif

    if (::connect(m_socketFd, reinterpret_cast<const sockaddr*>(&m_destAddr), sizeof(m_destAddr)) == 0) {
        m_connected.store(true, std::memory_order_release);
        PROXY_LOG_INFO("Connected UDS stream socket to '{destinationPath}'", m_destPath);
        return true;
    }

    PROXY_LOG_DEBUG("Initial UDS stream connect deferred for '{destinationPath}': {errorMessage}",
        m_destPath, std::strerror(errno));
    closeSocketLocked();
    return false;
}

bool UdsStreamOutputChannel::isReady() noexcept
{
    if (m_connected.load(std::memory_order_acquire)) {
        return true;
    }
    try {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        return m_connected.load(std::memory_order_acquire) || openAndConnectLocked();
    } catch (...) {
        return false;
    }
}

bool UdsStreamOutputChannel::writeFrameLocked(Common::Compat::span<const std::byte> message)
{
    if (message.size() > std::numeric_limits<std::uint32_t>::max()) {
        PROXY_LOG_ERROR("UDS frame exceeds 4 GiB limit: {bytes} bytes", message.size());
        return false;
    }

    std::array<std::byte, UdsStreamHeader::WireSize> hdrBuf { };
    UdsStreamHeader { .payloadLength = static_cast<std::uint32_t>(message.size()) }.encode(hdrBuf);

    std::array<iovec, 2> iovs { };
    iovs[0].iov_base = hdrBuf.data();
    iovs[0].iov_len = hdrBuf.size();
    iovs[1].iov_base = const_cast<std::byte*>(message.data());
    iovs[1].iov_len = message.size();

    return writeAllIov(m_socketFd, iovs.data(), message.empty() ? 1 : 2);
}

bool UdsStreamOutputChannel::send(Common::Compat::span<const std::byte> message)
{
    std::lock_guard<std::mutex> lock(m_sendMutex);

    if (!m_connected.load(std::memory_order_acquire) && !openAndConnectLocked()) {
        return false;
    }

    if (writeFrameLocked(message)) {
        return true;
    }

    const int firstErr = errno;
    if (firstErr == EPIPE || firstErr == ECONNRESET || firstErr == ENOTCONN || firstErr == EBADF) {
        if (openAndConnectLocked() && writeFrameLocked(message)) {
            return true;
        }
    } else {
        closeSocketLocked();
    }

    PROXY_LOG_ERROR_EVERY(std::chrono::seconds(5), "Failed to send UDS stream frame to '{destinationPath}': {errorMessage}",
        m_destPath, std::strerror(errno), message.size());
    return false;
}

std::size_t UdsStreamOutputChannel::sendBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages)
{
    if (messages.empty()) {
        return 0;
    }

    std::lock_guard<std::mutex> lock(m_sendMutex);
    if (!m_connected.load(std::memory_order_acquire) && !openAndConnectLocked()) {
        return 0;
    }

    constexpr std::size_t kMaxChunk = 32;
    std::array<std::array<std::byte, UdsStreamHeader::WireSize>, kMaxChunk> headers { };
    std::array<iovec, kMaxChunk * 2> iovs { };

    std::size_t totalSent = 0;
    while (totalSent < messages.size()) {
        const std::size_t chunk = std::min(kMaxChunk, messages.size() - totalSent);
        int iovCount = 0;
        for (std::size_t i = 0; i < chunk; ++i) {
            const auto& msg = messages[totalSent + i];
            if (msg.size() > std::numeric_limits<std::uint32_t>::max()) {
                return totalSent;
            }
            UdsStreamHeader { .payloadLength = static_cast<std::uint32_t>(msg.size()) }.encode(headers[i]);
            iovs[iovCount].iov_base = headers[i].data();
            iovs[iovCount].iov_len = UdsStreamHeader::WireSize;
            ++iovCount;
            if (!msg.empty()) {
                iovs[iovCount].iov_base = const_cast<std::byte*>(msg.data());
                iovs[iovCount].iov_len = msg.size();
                ++iovCount;
            }
        }

        if (!writeAllIov(m_socketFd, iovs.data(), iovCount)) {
            closeSocketLocked();
            break;
        }
        totalSent += chunk;
    }

    return totalSent;
}

} // namespace Proxy::Backend::Uds
