#pragma once

#include "common/compat/Span.hpp"
#include "common/net/SocketAddress.hpp"
#include <atomic>
#include <cstddef>

namespace Common::Net {

/**
 * @brief Sends a datagram on a lazily-connected POSIX socket with transient-buffer retries.
 *
 * Handles lazy `::connect()`, `EISCONN` state synchronization, bounded `ENOBUFS`/`EAGAIN` backoff,
 * `EDESTADDRREQ` reconnection, and optional reachability error (`ECONNREFUSED`/`ENETUNREACH`/`ENETDOWN`)
 * connection refresh.
 *
 * @param socketFd Open datagram socket file descriptor.
 * @param connected Atomic flag tracking whether the socket is currently connected to @p destAddr.
 * @param destAddr Pointer to a native socket address structure (e.g. `sockaddr_in`, `sockaddr_un`).
 * @param destAddrLen Size of @p destAddr in bytes.
 * @param message Payload bytes to transmit.
 * @param refreshOnReachabilityError If true, retries `::connect()` + `::send()` on ICMP/route errors.
 * @return Number of bytes sent, or -1 on failure (with `errno` preserved from the last syscall).
 */
std::ptrdiff_t sendConnectedDatagram(
    int socketFd,
    std::atomic<bool>& connected,
    const void* destAddr,
    std::size_t destAddrLen,
    Common::Compat::span<const std::byte> message,
    bool refreshOnReachabilityError);

/**
 * @brief SocketAddress overload for sendConnectedDatagram().
 */
std::ptrdiff_t sendConnectedDatagram(
    int socketFd,
    std::atomic<bool>& connected,
    const SocketAddress& destAddr,
    Common::Compat::span<const std::byte> message,
    bool refreshOnReachabilityError);

} // namespace Common::Net
