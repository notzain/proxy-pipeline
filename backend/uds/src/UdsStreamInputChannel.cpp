#include "backend/uds/UdsStreamInputChannel.hpp"
#include "backend/memory/Lease.hpp"
#include "log/Log.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>

namespace Proxy::Backend::Uds {

namespace {

    constexpr int kRecvBufferBytes = 8 * 1024 * 1024;
    constexpr int kListenBacklog = 16;

    void setNonBlocking(int fd) noexcept
    {
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) {
            (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        }
    }

    bool pollReadable(int fd, std::chrono::steady_clock::time_point deadline, bool nonBlocking) noexcept
    {
        int pollMs = 0;
        if (!nonBlocking) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return false;
            }
            const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
            pollMs = static_cast<int>(std::max<std::int64_t>(1, rem.count()));
        }

        pollfd pfd { .fd = fd, .events = POLLIN, .revents = 0 };
        while (true) {
            const int rc = ::poll(&pfd, 1, pollMs);
            if (rc < 0 && errno == EINTR) {
                continue;
            }
            return rc > 0;
        }
    }

    void noopSettle(void*, ::Backend::Settlement) noexcept { }

    void deleteHeapBuffer(void* raw) noexcept
    {
        delete static_cast<std::vector<std::byte>*>(raw);
    }

    std::string_view describeUdsHeapBacking(const void*) noexcept
    {
        return "uds:stream(heap)";
    }

} // namespace

UdsStreamInputChannel::UdsStreamInputChannel(
    std::string name,
    std::string socketPath,
    std::shared_ptr<Common::Memory::BufferPool> pool)
    : ::Backend::IInputChannel(std::move(name))
    , m_socketPath(std::move(socketPath))
    , m_pool(pool ? std::move(pool) : std::make_shared<Common::Memory::BufferPool>())
{
    openAndBindSocket();
}

UdsStreamInputChannel::~UdsStreamInputChannel()
{
    closeSockets();
}

void UdsStreamInputChannel::resetPartialFrame() noexcept
{
    m_headerBytesRead = 0;
    m_expectedPayloadLen = 0;
    m_payloadBytesRead = 0;
    if (m_activePoolBlock.has_value()) {
        if (m_pool) {
            m_pool->release(m_activePoolBlock->blockIndex);
        }
        m_activePoolBlock.reset();
    }
    m_activeHeapBuf.reset();
}

void UdsStreamInputChannel::closeClient() noexcept
{
    resetPartialFrame();
    if (m_clientFd >= 0) {
        ::close(m_clientFd);
        m_clientFd = -1;
    }
}

void UdsStreamInputChannel::closeSockets() noexcept
{
    closeClient();
    if (m_listenFd >= 0) {
        ::close(m_listenFd);
        m_listenFd = -1;
    }
    if (!m_socketPath.empty()) {
        ::unlink(m_socketPath.c_str());
    }
}

void UdsStreamInputChannel::openAndBindSocket()
{
    closeSockets();

    m_listenFd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (m_listenFd < 0) {
        PROXY_LOG_ERROR("Failed to create UDS stream socket: {errorMessage}", std::strerror(errno));
        return;
    }

    int rcvbuf = kRecvBufferBytes;
    (void)::setsockopt(m_listenFd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    setNonBlocking(m_listenFd);

    if (m_socketPath.size() >= sizeof(sockaddr_un::sun_path)) {
        PROXY_LOG_ERROR("Socket path too long: '{socketPath}'", m_socketPath);
        closeSockets();
        return;
    }

    std::filesystem::path p(m_socketPath);
    if (p.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(p.parent_path(), ec);
    }

    ::unlink(m_socketPath.c_str());

    sockaddr_un addr { };
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, m_socketPath.c_str(), sizeof(addr.sun_path) - 1);

    if (::bind(m_listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0
        || ::listen(m_listenFd, kListenBacklog) < 0) {
        PROXY_LOG_ERROR("Failed to bind/listen on UDS stream socket '{socketPath}': {errorMessage}",
            m_socketPath, std::strerror(errno));
        closeSockets();
        return;
    }

    PROXY_LOG_INFO("Listening on UDS stream path '{socketPath}'", m_socketPath);
}

bool UdsStreamInputChannel::tryAcceptClient() noexcept
{
    if (m_listenFd < 0) {
        return false;
    }
    while (true) {
        const int fd = ::accept(m_listenFd, nullptr, nullptr);
        if (fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        int rcvbuf = kRecvBufferBytes;
        (void)::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
#if defined(SO_NOSIGPIPE)
        int noSigPipe = 1;
        (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, sizeof(noSigPipe));
#endif
        setNonBlocking(fd);
        m_clientFd = fd;
        return true;
    }
}

UdsStreamInputChannel::ReadStatus UdsStreamInputChannel::readInto(
    std::byte* dst,
    std::size_t& bytesRead,
    std::size_t targetBytes) noexcept
{
    while (bytesRead < targetBytes) {
        const ssize_t n = ::recv(m_clientFd, dst + bytesRead, targetBytes - bytesRead, 0);
        if (n > 0) {
            bytesRead += static_cast<std::size_t>(n);
            continue;
        }
        if (n == 0) {
            return ReadStatus::Closed;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return ReadStatus::WouldBlock;
        }
        return ReadStatus::Closed;
    }
    return ReadStatus::Complete;
}

void UdsStreamInputChannel::allocatePayloadBuffer()
{
    if (m_expectedPayloadLen <= m_pool->blockSize()) {
        m_activePoolBlock = m_pool->acquireBlock();
    }
    if (!m_activePoolBlock.has_value()) {
        m_activeHeapBuf = std::make_unique<std::vector<std::byte>>(m_expectedPayloadLen);
    }
}

void UdsStreamInputChannel::finalizeFrame(::Backend::IngressFrame& outFrame) noexcept
{
    if (m_activePoolBlock.has_value()) {
        const auto block = *m_activePoolBlock;
        m_activePoolBlock.reset();
        outFrame.assign(
            Common::Compat::span<const std::byte>(block.writable.data(), m_expectedPayloadLen),
            *m_pool,
            block.blockIndex,
            ::Backend::PayloadFormat::Enveloped);
    } else if (m_activeHeapBuf) {
        auto* ownedVec = m_activeHeapBuf.release();
        auto lease = ::Backend::Lease::make<
            std::vector<std::byte>,
            &noopSettle,
            &deleteHeapBuffer,
            &describeUdsHeapBacking>(ownedVec);
        outFrame.assign(
            Common::Compat::span<const std::byte>(ownedVec->data(), ownedVec->size()),
            std::move(lease),
            ::Backend::PayloadFormat::Enveloped);
    } else {
        outFrame.assign(Common::Compat::span<const std::byte> { }, { }, ::Backend::PayloadFormat::Enveloped);
    }

    m_headerBytesRead = 0;
    m_expectedPayloadLen = 0;
    m_payloadBytesRead = 0;
}

BatchResult UdsStreamInputChannel::receiveBatch(
    Common::Compat::span<::Backend::IngressFrame> frames,
    Timeout timeout)
{
    if (frames.empty()) {
        return BatchResult::ok(0);
    }

    if (m_listenFd < 0) {
        openAndBindSocket();
        if (m_listenFd < 0) {
            return BatchResult::err(Common::Net::ReceiveBatchFailure {
                0,
                Common::Net::ReceiveFailure { std::make_error_code(std::errc::bad_file_descriptor) } });
        }
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::size_t received = 0;

    while (received < frames.size()) {
        const bool nonBlocking = (received > 0) || (timeout.count() <= 0);

        if (m_clientFd < 0 && !tryAcceptClient()) {
            if (nonBlocking || !pollReadable(m_listenFd, deadline, false) || !tryAcceptClient()) {
                return received > 0
                    ? BatchResult::ok(received)
                    : BatchResult::err(Common::Net::ReceiveBatchFailure { 0, Common::Net::ReceiveTimeout { } });
            }
        }

        // Phase 1: Read and validate 8-byte UdsStreamHeader
        if (m_headerBytesRead < UdsStreamHeader::WireSize) {
            const auto st = readInto(m_headerBuf.data(), m_headerBytesRead, UdsStreamHeader::WireSize);
            if (st == ReadStatus::Closed) {
                closeClient();
                if (received > 0) {
                    return BatchResult::ok(received);
                }
                continue;
            }
            if (st == ReadStatus::WouldBlock) {
                if (nonBlocking || !pollReadable(m_clientFd, deadline, false)) {
                    return received > 0
                        ? BatchResult::ok(received)
                        : BatchResult::err(Common::Net::ReceiveBatchFailure { 0, Common::Net::ReceiveTimeout { } });
                }
                continue;
            }

            const auto hdr = UdsStreamHeader::decode(m_headerBuf);
            if (!hdr) {
                PROXY_LOG_ERROR("Invalid UDS stream header magic on '{socketPath}'; closing peer connection", m_socketPath);
                closeClient();
                if (received > 0) {
                    return BatchResult::ok(received);
                }
                continue;
            }

            constexpr std::uint32_t kMaxFrameBytes = 64u * 1024u * 1024u;
            if (hdr->payloadLength > kMaxFrameBytes) {
                PROXY_LOG_ERROR("UDS stream frame length {payloadLength} exceeds max {maxFrameBytes} on '{socketPath}'; closing peer connection",
                    hdr->payloadLength, kMaxFrameBytes, m_socketPath);
                closeClient();
                if (received > 0) {
                    return BatchResult::ok(received);
                }
                continue;
            }

            m_expectedPayloadLen = hdr->payloadLength;
            m_payloadBytesRead = 0;
            if (m_expectedPayloadLen == 0) {
                finalizeFrame(frames[received++]);
                continue;
            }
            allocatePayloadBuffer();
        }

        // Phase 2: Read payload into pooled block or heap buffer
        std::byte* destPtr = m_activePoolBlock.has_value()
            ? m_activePoolBlock->writable.data()
            : m_activeHeapBuf->data();

        const auto st = readInto(destPtr, m_payloadBytesRead, m_expectedPayloadLen);
        if (st == ReadStatus::Closed) {
            closeClient();
            if (received > 0) {
                return BatchResult::ok(received);
            }
            continue;
        }
        if (st == ReadStatus::WouldBlock) {
            if (nonBlocking || !pollReadable(m_clientFd, deadline, false)) {
                return received > 0
                    ? BatchResult::ok(received)
                    : BatchResult::err(Common::Net::ReceiveBatchFailure { 0, Common::Net::ReceiveTimeout { } });
            }
            continue;
        }

        finalizeFrame(frames[received++]);
    }

    return BatchResult::ok(received);
}

} // namespace Proxy::Backend::Uds
