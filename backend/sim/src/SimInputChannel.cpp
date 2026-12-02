#include "SimInputChannel.hpp"
#include "log/Log.hpp"
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <system_error>
#include <thread>
#include <unistd.h>

namespace Proxy::Backend::Sim {

SimInputChannel::SimInputChannel(
    std::string channelName,
    std::string socketPath,
    std::string eventHost,
    int eventPort,
    std::string handlerName,
    std::shared_ptr<Common::Memory::BufferPool> pool)
    : ::Backend::IInputChannel(channelName)
    , m_channelName(std::move(channelName))
    , m_socketPath(std::move(socketPath))
    , m_handlerName(std::move(handlerName))
    , m_eventEmitter(std::move(eventHost), eventPort)
    , m_poolWindow(std::move(pool))
{
    m_serverFd = ::socket(AF_UNIX, SOCK_DGRAM, 0);
    if (m_serverFd >= 0) {
        ::unlink(m_socketPath.c_str());
        sockaddr_un addr { };
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, m_socketPath.c_str(), sizeof(addr.sun_path) - 1);
        if (::bind(m_serverFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            PROXY_LOG_WARN("Failed to bind IPC socket '{socketPath}': {errorMessage}", m_socketPath, strerror(errno));
            ::close(m_serverFd);
            m_serverFd = -1;
        } else {
            int flags = ::fcntl(m_serverFd, F_GETFL, 0);
            ::fcntl(m_serverFd, F_SETFL, flags | O_NONBLOCK);
            int rcvbuf = 4 * 1024 * 1024;
            ::setsockopt(m_serverFd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
        }
    }
}

SimInputChannel::~SimInputChannel()
{
    if (m_serverFd >= 0) {
        ::close(m_serverFd);
        ::unlink(m_socketPath.c_str());
    }
}

BatchResult SimInputChannel::receiveBatch(
    Common::Compat::span<::Backend::IngressFrame> frames,
    Timeout timeout)
{
    if (frames.empty() || m_serverFd < 0) {
        return frames.empty()
            ? BatchResult::err({ 0, Common::Net::ReceiveFailure { std::make_error_code(std::errc::invalid_argument) } })
            : BatchResult::err({ 0, Common::Net::ReceiveClosed { } });
    }

    for (auto& frame : frames) {
        frame.reset();
    }

    const std::size_t batchSize = m_poolWindow.prepare(frames.size());
    if (batchSize == 0) {
        return BatchResult::err({ 0, Common::Net::ReceiveTimeout { } });
    }

    std::size_t count = 0;
    std::size_t validCount = 0;
    bool truncated = false;
    auto start = std::chrono::steady_clock::now();

    while (count < batchSize) {
        const auto receiveBuffer = m_poolWindow[validCount].writable;
        iovec iov { receiveBuffer.data(), receiveBuffer.size() };
        msghdr msg { };
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        const ssize_t n = ::recvmsg(m_serverFd, &msg, 0);

        if (n >= 0) {
            const bool tooLarge = (msg.msg_flags & MSG_TRUNC) != 0
                || static_cast<std::size_t>(n) > receiveBuffer.size();
            if (tooLarge) {
                frames[count].reset();
                truncated = true;
            } else {
                const auto msgBytes = static_cast<std::size_t>(n);
                m_poolWindow.assignFrame(validCount, frames[count], msgBytes, ::Backend::PayloadFormat::Enveloped);
                ++validCount;
                m_eventEmitter.emit("hop", m_channelName, m_handlerName, m_channelName, "channel_received", frames[count].payload());
            }
            count++;
            continue;
        }

        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            m_poolWindow.consumeFirst(validCount);
            if (errno == EBADF || errno == ENOTSOCK) {
                return BatchResult::err({ count, Common::Net::ReceiveClosed { } });
            }
            return BatchResult::err({ count, Common::Net::ReceiveFailure { std::error_code(errno, std::generic_category()) } });
        }

        if (count > 0 || timeout.count() <= 0) {
            break;
        }

        auto elapsed = std::chrono::duration_cast<Timeout>(std::chrono::steady_clock::now() - start);
        if (elapsed >= timeout) {
            break;
        }

        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }

    m_poolWindow.consumeFirst(validCount);

    return count > 0
        ? (truncated
                  ? BatchResult::err(
                        { count, Common::Net::ReceiveFailure { std::make_error_code(std::errc::message_size) } })
                  : BatchResult::ok(count))
        : BatchResult::err({ 0, Common::Net::ReceiveTimeout { } });
}

} // namespace Proxy::Backend::Sim
