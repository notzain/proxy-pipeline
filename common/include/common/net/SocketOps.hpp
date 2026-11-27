#pragma once

#include "common/compat/Span.hpp"
#include "common/net/SocketAddress.hpp"
#include <cstddef>
#include <string_view>
#include <sys/types.h>

namespace Common::Net {

/**
 * @brief Binds a socket to a SocketAddress endpoint.
 * @return True on success, false if the address is invalid or `::bind()` fails (`errno` preserved).
 */
bool bind(int socketFd, const SocketAddress& addr) noexcept;

/**
 * @brief Connects a socket to a SocketAddress endpoint.
 * @return True on success, false if the address is invalid or `::connect()` fails (`errno` preserved).
 */
bool connect(int socketFd, const SocketAddress& addr) noexcept;

/**
 * @brief Sends a datagram to a SocketAddress endpoint.
 * @return Number of bytes sent, or -1 if the address is invalid (`EINVAL`) or `::sendto()` fails.
 */
ssize_t sendTo(
    int socketFd,
    const SocketAddress& addr,
    Common::Compat::span<const std::byte> data,
    int flags = 0) noexcept;

/**
 * @brief Convenience overload of sendTo() for string payloads.
 */
ssize_t sendTo(
    int socketFd,
    const SocketAddress& addr,
    std::string_view text,
    int flags = 0) noexcept;

/**
 * @brief Accepts an incoming connection and populates @p outPeer with the remote endpoint.
 * @return Accepted client file descriptor, or -1 on error (`errno` preserved).
 */
int accept(int serverFd, SocketAddress& outPeer) noexcept;

/**
 * @brief Queries the local bound endpoint of a socket into @p outLocal.
 * @return True on success, false if `::getsockname()` fails.
 */
bool getLocalAddress(int socketFd, SocketAddress& outLocal) noexcept;

} // namespace Common::Net
