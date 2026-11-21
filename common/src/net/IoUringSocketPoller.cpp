#if defined(__linux__)

#include "IoUringSocketPoller.hpp"
#include "PosixSocketPoller.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <liburing.h>
#include <optional>
#include <sys/socket.h>
#include <system_error>
#include <variant>

namespace Common::Net {

struct IoUringSocketPoller::RingImpl {
    struct io_uring ring { };
    sockaddr_storage ss { };
    struct iovec iov { };
    struct msghdr msg { };
    bool initialized { false };
};

IoUringSocketPoller::IoUringSocketPoller()
    : m_impl(new RingImpl())
{
    int ret = io_uring_queue_init(64, &m_impl->ring, 0);
    if (ret >= 0) {
        m_impl->initialized = true;
    }
}

IoUringSocketPoller::~IoUringSocketPoller()
{
    if (m_impl) {
        if (m_impl->initialized) {
            io_uring_queue_exit(&m_impl->ring);
        }
        delete m_impl;
        m_impl = nullptr;
    }
}

BytesResult IoUringSocketPoller::receive(
    int socketFd,
    Common::Compat::span<std::byte> destination,
    Timeout timeout,
    SocketAddress* outSourceAddress)
{
    if (!m_impl || !m_impl->initialized || socketFd < 0 || destination.empty()) {
        if (socketFd < 0) {
            return BytesResult::err(ReceiveClosed { });
        }
        if (destination.empty()) {
            return BytesResult::err(ReceiveFailure { std::make_error_code(std::errc::invalid_argument) });
        }
        PosixSocketPoller fallback;
        return fallback.receive(socketFd, destination, timeout, outSourceAddress);
    }

    // Fast-path: speculative non-blocking read avoids ring submission when data is ready
    {
        sockaddr_storage directSs { };
        iovec directIov { destination.data(), destination.size() };
        msghdr directMsg { };
        directMsg.msg_name = outSourceAddress ? &directSs : nullptr;
        directMsg.msg_namelen = outSourceAddress ? sizeof(directSs) : 0;
        directMsg.msg_iov = &directIov;
        directMsg.msg_iovlen = 1;
        const ssize_t directBytes = ::recvmsg(socketFd, &directMsg, MSG_DONTWAIT);

        if (directBytes >= 0) {
            if ((directMsg.msg_flags & MSG_TRUNC) != 0
                || static_cast<std::size_t>(directBytes) > destination.size()) {
                return BytesResult::err(ReceiveFailure { std::make_error_code(std::errc::message_size) });
            }
            if (outSourceAddress) {
                outSourceAddress->setFromNative(&directSs, directMsg.msg_namelen);
            }
            return BytesResult::ok(static_cast<std::size_t>(directBytes));
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            if (errno == EBADF || errno == ENOTSOCK) {
                return BytesResult::err(ReceiveClosed { });
            }
            return BytesResult::err(ReceiveFailure { std::error_code(errno, std::generic_category()) });
        }
    }

    if (timeout.count() == 0) {
        return BytesResult::err(ReceiveTimeout { });
    }

    struct io_uring_sqe* sqe = io_uring_get_sqe(&m_impl->ring);
    if (!sqe) {
        return BytesResult::err(
            ReceiveFailure { std::make_error_code(std::errc::resource_unavailable_try_again) });
    }

    constexpr std::uint64_t kRecvUserData = 1;
    constexpr std::uint64_t kCancelUserData = 2;

    m_impl->ss = sockaddr_storage { };
    m_impl->iov = iovec { };
    m_impl->iov.iov_base = destination.data();
    m_impl->iov.iov_len = destination.size();

    m_impl->msg = msghdr { };
    m_impl->msg.msg_iov = &m_impl->iov;
    m_impl->msg.msg_iovlen = 1;
    if (outSourceAddress) {
        m_impl->msg.msg_name = &m_impl->ss;
        m_impl->msg.msg_namelen = sizeof(m_impl->ss);
    }

    io_uring_prep_recvmsg(sqe, socketFd, &m_impl->msg, 0);
    io_uring_sqe_set_data64(sqe, kRecvUserData);

    int ret = io_uring_submit(&m_impl->ring);
    if (ret < 0) {
        return BytesResult::err(ReceiveFailure { std::error_code(-ret, std::generic_category()) });
    }

    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(timeout).count();
    struct __kernel_timespec ts { };
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;

    struct io_uring_cqe* cqe = nullptr;
    ret = io_uring_wait_cqe_timeout(&m_impl->ring, &cqe, &ts);

    BytesResult receiveResult = BytesResult::err(ReceiveTimeout { });

    if (ret < 0) {
        // Timeout or interruption: cancel the in-flight recvmsg SQE and reap all CQEs
        // before returning so the kernel never writes to m_impl->msg or destination after return.
        struct io_uring_sqe* cancelSqe = io_uring_get_sqe(&m_impl->ring);
        bool cancelSubmitted = false;
        if (cancelSqe) {
            io_uring_prep_cancel64(cancelSqe, kRecvUserData, 0);
            io_uring_sqe_set_data64(cancelSqe, kCancelUserData);
            cancelSubmitted = (io_uring_submit(&m_impl->ring) >= 0);
        }

        bool recvReaped = false;
        bool cancelReaped = !cancelSubmitted;
        while (!recvReaped || !cancelReaped) {
            struct io_uring_cqe* drainCqe = nullptr;
            if (io_uring_wait_cqe(&m_impl->ring, &drainCqe) < 0 || !drainCqe) {
                break;
            }
            const auto tag = io_uring_cqe_get_data64(drainCqe);
            if (tag == kRecvUserData) {
                if (drainCqe->res >= 0) {
                    if ((m_impl->msg.msg_flags & MSG_TRUNC) != 0
                        || static_cast<std::size_t>(drainCqe->res) > destination.size()) {
                        receiveResult = BytesResult::err(
                            ReceiveFailure { std::make_error_code(std::errc::message_size) });
                    } else {
                        receiveResult = BytesResult::ok(static_cast<std::size_t>(drainCqe->res));
                    }
                    if (outSourceAddress && receiveResult.isOk()) {
                        outSourceAddress->setFromNative(&m_impl->ss, m_impl->msg.msg_namelen);
                    }
                } else if (-drainCqe->res != ECANCELED && -drainCqe->res != EAGAIN) {
                    receiveResult = BytesResult::err(
                        (-drainCqe->res == EBADF || -drainCqe->res == ENOTSOCK)
                            ? ReceiveError(ReceiveClosed { })
                            : ReceiveError(ReceiveFailure { std::error_code(-drainCqe->res, std::generic_category()) }));
                }
                recvReaped = true;
            } else if (tag == kCancelUserData) {
                cancelReaped = true;
            }
            io_uring_cqe_seen(&m_impl->ring, drainCqe);
        }
        if (!receiveResult.isOk() && !receiveResult.unwrapErr().is<ReceiveTimeout>() && ret != -ETIME) {
            return BytesResult::err(ReceiveFailure { std::error_code(-ret, std::generic_category()) });
        }
        return receiveResult;
    }

    if (cqe) {
        if (cqe->res >= 0) {
            if ((m_impl->msg.msg_flags & MSG_TRUNC) != 0
                || static_cast<std::size_t>(cqe->res) > destination.size()) {
                receiveResult = BytesResult::err(ReceiveFailure { std::make_error_code(std::errc::message_size) });
            } else {
                receiveResult = BytesResult::ok(static_cast<std::size_t>(cqe->res));
            }
            if (outSourceAddress && receiveResult.isOk()) {
                outSourceAddress->setFromNative(&m_impl->ss, m_impl->msg.msg_namelen);
            }
        } else if (-cqe->res != ECANCELED && -cqe->res != EAGAIN) {
            receiveResult = BytesResult::err(
                (-cqe->res == EBADF || -cqe->res == ENOTSOCK)
                    ? ReceiveError(ReceiveClosed { })
                    : ReceiveError(ReceiveFailure { std::error_code(-cqe->res, std::generic_category()) }));
        }
        io_uring_cqe_seen(&m_impl->ring, cqe);
    }

    return receiveResult;
}

BatchResult IoUringSocketPoller::receiveBatch(
    int socketFd,
    Common::Compat::span<PollerBufferSlot> slots,
    Timeout timeout,
    Common::Compat::span<SocketAddress> outSourceAddresses)
{
    if (socketFd < 0) {
        return BatchResult::err({ 0, ReceiveClosed { } });
    }
    if (slots.empty()) {
        return BatchResult::err({ 0, ReceiveFailure { std::make_error_code(std::errc::invalid_argument) } });
    }
    for (auto& slot : slots) {
        slot.size = 0;
        slot.truncated = false;
    }

    constexpr std::size_t kernelBatchMax = 32;
    const std::size_t batchTarget = std::min(slots.size(), kernelBatchMax);
    struct mmsghdr msgvec[kernelBatchMax] { };
    struct iovec iov[kernelBatchMax] { };
    sockaddr_storage addrs[kernelBatchMax] { };

    auto drainRecvmmsg = [&](std::size_t startIdx) -> std::optional<BatchResult> {
        const std::size_t countToRead = std::min(slots.size() - startIdx, kernelBatchMax);
        if (countToRead == 0) {
            return BatchResult::ok(startIdx);
        }
        for (std::size_t i = 0; i < countToRead; ++i) {
            const std::size_t slotIdx = startIdx + i;
            iov[i].iov_base = slots[slotIdx].buffer.data();
            iov[i].iov_len = slots[slotIdx].buffer.size();
            msgvec[i] = mmsghdr { };
            msgvec[i].msg_hdr.msg_iov = &iov[i];
            msgvec[i].msg_hdr.msg_iovlen = 1;
            if (slotIdx < outSourceAddresses.size()) {
                msgvec[i].msg_hdr.msg_name = &addrs[i];
                msgvec[i].msg_hdr.msg_namelen = sizeof(addrs[i]);
            }
        }

        const int received = ::recvmmsg(
            socketFd,
            msgvec,
            static_cast<unsigned int>(countToRead),
            MSG_DONTWAIT,
            nullptr);
        if (received > 0) {
            bool batchTruncated = false;
            for (int i = 0; i < received; ++i) {
                const std::size_t slotIdx = startIdx + static_cast<std::size_t>(i);
                const bool slotTruncated = (msgvec[i].msg_hdr.msg_flags & MSG_TRUNC) != 0
                    || msgvec[i].msg_len > iov[i].iov_len;
                slots[slotIdx].size = slotTruncated ? 0 : msgvec[i].msg_len;
                slots[slotIdx].truncated = slotTruncated;
                batchTruncated = batchTruncated || slotTruncated;
                if (slotIdx < outSourceAddresses.size()) {
                    outSourceAddresses[slotIdx].setFromNative(&addrs[i], msgvec[i].msg_hdr.msg_namelen);
                }
            }
            const std::size_t totalReceived = startIdx + static_cast<std::size_t>(received);
            if (batchTruncated) {
                return BatchResult::err(
                    { totalReceived, ReceiveFailure { std::make_error_code(std::errc::message_size) } });
            }
            return BatchResult::ok(totalReceived);
        }
        if (received < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            if (errno == EBADF || errno == ENOTSOCK) {
                return BatchResult::err({ startIdx, ReceiveClosed { } });
            }
            return BatchResult::err({ startIdx, ReceiveFailure { std::error_code(errno, std::generic_category()) } });
        }
        return std::nullopt;
    };

    // 1. Speculative non-blocking recvmmsg fast path
    if (auto fastResult = drainRecvmmsg(0)) {
        return *fastResult;
    }
    if (timeout.count() <= 0) {
        return BatchResult::err({ 0, ReceiveTimeout { } });
    }

    // 2. Wait for the first packet via io_uring receive()
    SocketAddress* firstAddr = (!outSourceAddresses.empty()) ? &outSourceAddresses[0] : nullptr;
    BytesResult firstResult = receive(socketFd, slots[0].buffer, timeout, firstAddr);
    if (!firstResult.isOk()) {
        const auto* failure = std::get_if<ReceiveFailure>(&firstResult.unwrapErr());
        slots[0].truncated = failure && failure->code == std::make_error_code(std::errc::message_size);
        return BatchResult::err({ 0, firstResult.unwrapErr() });
    }
    slots[0].size = firstResult.unwrap();
    slots[0].truncated = false;
    if (batchTarget <= 1) {
        return BatchResult::ok(1);
    }

    // 3. Drain any subsequent packets that arrived in the meantime with a single recvmmsg(MSG_DONTWAIT)
    if (auto followUp = drainRecvmmsg(1)) {
        return *followUp;
    }
    return BatchResult::ok(1);
}

} // namespace Common::Net

#endif // __linux__
