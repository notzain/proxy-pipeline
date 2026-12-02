#include "common/net/DatagramSender.hpp"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <sys/socket.h>
#include <sys/types.h>
#include <thread>

namespace Common::Net {

namespace {

    constexpr int maxBufferRetries = 64;
    constexpr auto initialBufferBackoff = std::chrono::microseconds(20);
    constexpr auto maxBufferBackoff = std::chrono::microseconds(1000);

    ssize_t sendOnce(
        int socketFd,
        std::atomic<bool>& connected,
        const sockaddr* destAddr,
        socklen_t destAddrLen,
        Common::Compat::span<const std::byte> message)
    {
        if (connected.load(std::memory_order_relaxed)) {
            return ::send(socketFd, reinterpret_cast<const char*>(message.data()), message.size(), 0);
        }
        return ::sendto(socketFd, reinterpret_cast<const char*>(message.data()), message.size(), 0, destAddr, destAddrLen);
    }

    ssize_t connectAndSend(
        int socketFd,
        std::atomic<bool>& connected,
        const sockaddr* destAddr,
        socklen_t destAddrLen,
        Common::Compat::span<const std::byte> message)
    {
        const int connRes = ::connect(socketFd, destAddr, destAddrLen);
        if (connRes == 0 || errno == EISCONN) {
            connected.store(true, std::memory_order_relaxed);
            return ::send(socketFd, reinterpret_cast<const char*>(message.data()), message.size(), 0);
        }

        connected.store(false, std::memory_order_relaxed);
        ssize_t sent = ::sendto(
            socketFd, reinterpret_cast<const char*>(message.data()), message.size(), 0, destAddr, destAddrLen);
        if (sent < 0 && errno == EISCONN) {
            connected.store(true, std::memory_order_relaxed);
            sent = ::send(socketFd, reinterpret_cast<const char*>(message.data()), message.size(), 0);
        }
        return sent;
    }

} // namespace

std::ptrdiff_t sendConnectedDatagram(
    int socketFd,
    std::atomic<bool>& connected,
    const void* rawDestAddr,
    std::size_t rawDestAddrLen,
    Common::Compat::span<const std::byte> message,
    bool refreshOnReachabilityError)
{
    const auto* destAddr = static_cast<const sockaddr*>(rawDestAddr);
    const auto destAddrLen = static_cast<socklen_t>(rawDestAddrLen);
    ssize_t sent = -1;
    if (connected.load(std::memory_order_relaxed)) {
        sent = ::send(socketFd, reinterpret_cast<const char*>(message.data()), message.size(), 0);
        if (refreshOnReachabilityError && sent < 0
            && (errno == ECONNREFUSED || errno == ENETUNREACH || errno == ENETDOWN)) {
            if (::connect(socketFd, destAddr, destAddrLen) == 0) {
                sent = ::send(socketFd, reinterpret_cast<const char*>(message.data()), message.size(), 0);
            }
        }
    } else {
        sent = connectAndSend(socketFd, connected, destAddr, destAddrLen, message);
    }

    if (sent < 0 && (errno == ENOBUFS || errno == EAGAIN)) {
        auto backoff = initialBufferBackoff;
        for (int retry = 0; retry < maxBufferRetries && sent < 0; ++retry) {
            if (retry < 10) {
                std::this_thread::yield();
            } else {
                std::this_thread::sleep_for(backoff);
                backoff = std::min(backoff * 2, maxBufferBackoff);
            }
            sent = sendOnce(socketFd, connected, destAddr, destAddrLen, message);
        }
    } else if (sent < 0 && errno == EDESTADDRREQ) {
        sent = connectAndSend(socketFd, connected, destAddr, destAddrLen, message);
    }

    return sent;
}

std::ptrdiff_t sendConnectedDatagram(
    int socketFd,
    std::atomic<bool>& connected,
    const SocketAddress& destAddr,
    Common::Compat::span<const std::byte> message,
    bool refreshOnReachabilityError)
{
    sockaddr_storage ss { };
    const std::size_t addrLen = destAddr.toNative(&ss, sizeof(ss));
    if (addrLen == 0) {
        errno = EINVAL;
        return -1;
    }
    return sendConnectedDatagram(
        socketFd,
        connected,
        &ss,
        addrLen,
        message,
        refreshOnReachabilityError);
}

} // namespace Common::Net
