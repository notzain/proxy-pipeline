#include "common/net/SocketOps.hpp"
#include <cerrno>
#include <sys/socket.h>

namespace Common::Net {

bool bind(int socketFd, const SocketAddress& addr) noexcept
{
    sockaddr_storage ss { };
    const std::size_t addrLen = addr.toNative(&ss, sizeof(ss));
    if (addrLen == 0) {
        errno = EINVAL;
        return false;
    }
    return ::bind(socketFd, reinterpret_cast<const sockaddr*>(&ss), static_cast<socklen_t>(addrLen)) == 0;
}

bool connect(int socketFd, const SocketAddress& addr) noexcept
{
    sockaddr_storage ss { };
    const std::size_t addrLen = addr.toNative(&ss, sizeof(ss));
    if (addrLen == 0) {
        errno = EINVAL;
        return false;
    }
    return ::connect(socketFd, reinterpret_cast<const sockaddr*>(&ss), static_cast<socklen_t>(addrLen)) == 0;
}

ssize_t sendTo(
    int socketFd,
    const SocketAddress& addr,
    Common::Compat::span<const std::byte> data,
    int flags) noexcept
{
    sockaddr_storage ss { };
    const std::size_t addrLen = addr.toNative(&ss, sizeof(ss));
    if (addrLen == 0) {
        errno = EINVAL;
        return -1;
    }
    return ::sendto(
        socketFd,
        reinterpret_cast<const char*>(data.data()),
        data.size(),
        flags,
        reinterpret_cast<const sockaddr*>(&ss),
        static_cast<socklen_t>(addrLen));
}

ssize_t sendTo(
    int socketFd,
    const SocketAddress& addr,
    std::string_view text,
    int flags) noexcept
{
    return sendTo(
        socketFd,
        addr,
        Common::Compat::span<const std::byte>(reinterpret_cast<const std::byte*>(text.data()), text.size()),
        flags);
}

int accept(int serverFd, SocketAddress& outPeer) noexcept
{
    sockaddr_storage ss { };
    socklen_t len = sizeof(ss);
    const int clientFd = ::accept(serverFd, reinterpret_cast<sockaddr*>(&ss), &len);
    if (clientFd >= 0) {
        outPeer.setFromNative(&ss, len);
    }
    return clientFd;
}

bool getLocalAddress(int socketFd, SocketAddress& outLocal) noexcept
{
    sockaddr_storage ss { };
    socklen_t len = sizeof(ss);
    if (::getsockname(socketFd, reinterpret_cast<sockaddr*>(&ss), &len) != 0) {
        return false;
    }
    outLocal.setFromNative(&ss, len);
    return true;
}

} // namespace Common::Net
