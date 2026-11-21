#include "SimInputChannel.hpp"
#include "backend/message/EnvelopeHeader.hpp"
#include "backend/message/MessageView.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <fmt/core.h>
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
    , m_eventHost(std::move(eventHost))
    , m_eventPort(eventPort)
    , m_handlerName(std::move(handlerName))
    , m_poolWindow(std::move(pool))
{
    m_eventFd = ::socket(AF_INET, SOCK_DGRAM, 0);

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
    if (m_eventFd >= 0) {
        ::close(m_eventFd);
    }
}

void SimInputChannel::emitEvent(Common::Compat::span<const std::byte> payload, std::string_view status)
{
    if (m_eventFd < 0 || m_eventHost.empty() || m_eventPort <= 0) {
        return;
    }

    // Inspect if envelope is present
    std::string text;
    std::string fullText;
    Common::Compat::span<const std::byte> appPayload = payload;

    if (auto optView = ::Backend::MessageView::from(payload)) {
        appPayload = optView->payload();
    }

    std::size_t previewLen = std::min(appPayload.size(), std::size_t(64));
    text.reserve(previewLen);
    for (std::size_t i = 0; i < previewLen; ++i) {
        char c = static_cast<char>(appPayload[i]);
        if (c == '"' || c == '\\') {
            text += '\\';
        }
        text += (c >= 32 && c <= 126) ? c : '.';
    }

    std::size_t maxFull = std::min(appPayload.size(), std::size_t(2048));
    fullText.reserve(maxFull);
    for (std::size_t i = 0; i < maxFull; ++i) {
        char c = static_cast<char>(appPayload[i]);
        if (c == '"' || c == '\\') {
            fullText += '\\';
        } else if (c == '\n') {
            fullText += "\\n";
            continue;
        } else if (c == '\r') {
            fullText += "\\r";
            continue;
        } else if (c == '\t') {
            fullText += "\\t";
            continue;
        }
        fullText += (c >= 32 && c <= 126) ? c : '.';
    }

    auto nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch())
                     .count();

    std::string json = fmt::format(
        R"({{"timestampNs":{},"type":"hop","source":"{}","target":"{}","channel":"{}","status":"{}","bytes":{},"summary":"{}","payload":"{}"}})",
        nowNs, m_channelName, m_handlerName, m_channelName, status, appPayload.size(), text, fullText);

    sockaddr_in dest { };
    dest.sin_family = AF_INET;
    dest.sin_port = htons(static_cast<uint16_t>(m_eventPort));
    ::inet_pton(AF_INET, m_eventHost.c_str(), &dest.sin_addr);

    ::sendto(m_eventFd, json.data(), json.size(), 0, reinterpret_cast<sockaddr*>(&dest), sizeof(dest));
}

BytesResult SimInputChannel::receiveFrame(::Backend::IngressFrame& frame, Timeout timeout)
{
    frame.reset();
    BatchResult result = receiveBatch(Common::Compat::span<::Backend::IngressFrame>(&frame, 1), timeout);
    if (!result.isOk()) {
        return BytesResult::err(result.unwrapErr().cause);
    }
    return BytesResult::ok(frame.size());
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
        const auto receiveBuffer = m_poolWindow[validCount].writable.first(
            std::min(m_poolWindow[validCount].writable.size(), ::Backend::MaxEnvelopeFrameBytes));
        iovec iov { receiveBuffer.data(), receiveBuffer.size() };
        msghdr msg { };
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        const ssize_t n = ::recvmsg(m_serverFd, &msg, 0);

        if (n >= 0) {
            const bool tooLarge = (msg.msg_flags & MSG_TRUNC) != 0
                || static_cast<std::size_t>(n) > receiveBuffer.size()
                || static_cast<std::size_t>(n) > ::Backend::MaxEnvelopeFrameBytes;
            if (tooLarge) {
                frames[count].reset();
                truncated = true;
            } else {
                const auto msgBytes = static_cast<std::size_t>(n);
                frames[count].assign(
                    receiveBuffer.subspan(0, msgBytes),
                    std::move(m_poolWindow[validCount].lease),
                    ::Backend::PayloadFormat::Enveloped);
                ++validCount;
                emitEvent(frames[count].payload(), "channel_received");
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
