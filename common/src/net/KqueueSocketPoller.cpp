#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)

#include "KqueueSocketPoller.hpp"

#include <cerrno>
#include <chrono>
#include <optional>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <system_error>
#include <unistd.h>

namespace Common::Net {

namespace {

    BytesResult receiveError(int error)
    {
        if (error == EBADF || error == ENOTSOCK) {
            return BytesResult::err(ReceiveClosed { });
        }
        if (error == EAGAIN || error == EWOULDBLOCK) {
            return BytesResult::err(ReceiveTimeout { });
        }
        return BytesResult::err(ReceiveFailure { std::error_code(error, std::generic_category()) });
    }

} // namespace

KqueueSocketPoller::KqueueSocketPoller()
{
    m_kqueueFd = ::kqueue();
}

KqueueSocketPoller::~KqueueSocketPoller()
{
    if (m_kqueueFd >= 0) {
        ::close(m_kqueueFd);
        m_kqueueFd = -1;
    }
}

bool KqueueSocketPoller::registerSocket(int socketFd)
{
    if (m_kqueueFd < 0) {
        return false;
    }
    if (socketFd == m_registeredSocketFd) {
        return true;
    }

    struct kevent change { };
    EV_SET(&change, socketFd, EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, nullptr);
    if (::kevent(m_kqueueFd, &change, 1, nullptr, 0, nullptr) < 0) {
        return false;
    }
    m_registeredSocketFd = socketFd;
    return true;
}

BytesResult KqueueSocketPoller::receive(
    int socketFd,
    Common::Compat::span<std::byte> destination,
    Timeout timeout,
    SocketAddress* outSourceAddress)
{
    if (m_kqueueFd < 0 || socketFd < 0) {
        return BytesResult::err(ReceiveClosed { });
    }
    if (destination.empty()) {
        return BytesResult::err(ReceiveFailure { std::make_error_code(std::errc::invalid_argument) });
    }

    sockaddr_storage address { };
    socklen_t addressLength = sizeof(address);
    sockaddr* addressPtr = outSourceAddress ? reinterpret_cast<sockaddr*>(&address) : nullptr;
    socklen_t* addressLengthPtr = outSourceAddress ? &addressLength : nullptr;
    auto readDatagram = [&]() -> BytesResult {
        iovec iov { destination.data(), destination.size() };
        msghdr msg { };
        msg.msg_name = addressPtr;
        msg.msg_namelen = addressLengthPtr ? *addressLengthPtr : 0;
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        const ssize_t bytes = ::recvmsg(socketFd, &msg, MSG_DONTWAIT);
        if (bytes >= 0) {
            if ((msg.msg_flags & MSG_TRUNC) != 0 || static_cast<std::size_t>(bytes) > destination.size()) {
                return BytesResult::err(ReceiveFailure { std::make_error_code(std::errc::message_size) });
            }
            if (outSourceAddress) {
                outSourceAddress->setFromNative(&address, msg.msg_namelen);
            }
            return BytesResult::ok(static_cast<std::size_t>(bytes));
        }
        return receiveError(errno);
    };

    auto result = readDatagram();
    if (result.isOk() || !result.unwrapErr().is<ReceiveTimeout>() || timeout.count() <= 0) {
        return result;
    }
    if (!registerSocket(socketFd)) {
        return BytesResult::err(ReceiveFailure { std::error_code(errno, std::generic_category()) });
    }

    auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(timeout).count();
    struct timespec waitTime { milliseconds / 1000, (milliseconds % 1000) * 1000000L };
    struct kevent events[8] { };
    int eventCount = ::kevent(m_kqueueFd, nullptr, 0, events, 8, &waitTime);
    if (eventCount < 0) {
        return receiveError(errno);
    }
    if (eventCount == 0) {
        return BytesResult::err(ReceiveTimeout { });
    }

    for (int i = 0; i < eventCount; ++i) {
        if (events[i].ident != static_cast<uintptr_t>(socketFd) || events[i].filter != EVFILT_READ) {
            continue;
        }
        if (events[i].flags & EV_EOF) {
            return BytesResult::err(ReceiveClosed { });
        }
        if (events[i].flags & EV_ERROR) {
            return receiveError(static_cast<int>(events[i].data));
        }
        return readDatagram();
    }

    return BytesResult::err(ReceiveTimeout { });
}

BatchResult KqueueSocketPoller::receiveBatch(
    int socketFd,
    Common::Compat::span<PollerBufferSlot> slots,
    Timeout timeout,
    Common::Compat::span<SocketAddress> outSourceAddresses)
{
    if (m_kqueueFd < 0 || socketFd < 0) {
        return BatchResult::err({ 0, ReceiveClosed { } });
    }
    if (slots.empty()) {
        return BatchResult::err({ 0, ReceiveFailure { std::make_error_code(std::errc::invalid_argument) } });
    }
    for (auto& slot : slots) {
        slot.size = 0;
        slot.truncated = false;
    }

    std::size_t count = 0;
    bool truncated = false;
    const std::size_t maxBatch = slots.size();

    auto drainNonBlocking = [&]() -> std::optional<BatchResult> {
        while (count < maxBatch) {
            sockaddr_storage ss { };
            iovec iov { slots[count].buffer.data(), slots[count].buffer.size() };
            msghdr msg { };
            msg.msg_name = count < outSourceAddresses.size() ? &ss : nullptr;
            msg.msg_namelen = count < outSourceAddresses.size() ? sizeof(ss) : 0;
            msg.msg_iov = &iov;
            msg.msg_iovlen = 1;
            const ssize_t bytes = ::recvmsg(socketFd, &msg, MSG_DONTWAIT);
            if (bytes >= 0) {
                const bool slotTruncated = (msg.msg_flags & MSG_TRUNC) != 0
                    || static_cast<std::size_t>(bytes) > slots[count].buffer.size();
                if (count < outSourceAddresses.size()) {
                    outSourceAddresses[count].setFromNative(&ss, msg.msg_namelen);
                }
                slots[count].size = slotTruncated ? 0 : static_cast<std::size_t>(bytes);
                slots[count].truncated = slotTruncated;
                truncated = truncated || slotTruncated;
                ++count;
                continue;
            }
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                if (errno == EBADF || errno == ENOTSOCK) {
                    return BatchResult::err({ count, ReceiveClosed { } });
                }
                return BatchResult::err({ count, ReceiveFailure { std::error_code(errno, std::generic_category()) } });
            }
            break;
        }
        return std::nullopt;
    };

    if (auto errResult = drainNonBlocking()) {
        return *errResult;
    }

    if (count > 0 || timeout.count() <= 0) {
        if (truncated) {
            return BatchResult::err({ count, ReceiveFailure { std::make_error_code(std::errc::message_size) } });
        }
        return count > 0
            ? BatchResult::ok(count)
            : BatchResult::err({ 0, ReceiveTimeout { } });
    }

    if (!registerSocket(socketFd)) {
        return BatchResult::err({ 0, ReceiveFailure { std::error_code(errno, std::generic_category()) } });
    }

    auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(timeout).count();
    struct timespec waitTime { milliseconds / 1000, (milliseconds % 1000) * 1000000L };
    struct kevent events[8] { };
    int eventCount = ::kevent(m_kqueueFd, nullptr, 0, events, 8, &waitTime);
    if (eventCount < 0) {
        if (errno == EBADF || errno == ENOTSOCK) {
            return BatchResult::err({ 0, ReceiveClosed { } });
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return BatchResult::err({ 0, ReceiveTimeout { } });
        }
        return BatchResult::err({ 0, ReceiveFailure { std::error_code(errno, std::generic_category()) } });
    }
    if (eventCount == 0) {
        return BatchResult::err({ 0, ReceiveTimeout { } });
    }

    bool ready = false;
    for (int i = 0; i < eventCount; ++i) {
        if (events[i].ident != static_cast<uintptr_t>(socketFd) || events[i].filter != EVFILT_READ) {
            continue;
        }
        if (events[i].flags & EV_EOF) {
            return BatchResult::err({ 0, ReceiveClosed { } });
        }
        if (events[i].flags & EV_ERROR) {
            const int err = static_cast<int>(events[i].data);
            if (err == EBADF || err == ENOTSOCK) {
                return BatchResult::err({ 0, ReceiveClosed { } });
            }
            return BatchResult::err({ 0, ReceiveFailure { std::error_code(err, std::generic_category()) } });
        }
        ready = true;
        break;
    }

    if (!ready) {
        return BatchResult::err({ 0, ReceiveTimeout { } });
    }

    if (auto errResult = drainNonBlocking()) {
        return *errResult;
    }

    if (truncated) {
        return BatchResult::err({ count, ReceiveFailure { std::make_error_code(std::errc::message_size) } });
    }
    return count > 0
        ? BatchResult::ok(count)
        : BatchResult::err({ 0, ReceiveTimeout { } });
}

} // namespace Common::Net

#endif // __APPLE__ || BSD
