#include "core/net/TcpInputChannel.hpp"
#include "backend/message/EnvelopeHeader.hpp"
#include "core/net/framing/AutoFramingParser.hpp"
#include "log/Log.hpp"
#include <arpa/inet.h>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace Core::Net {

namespace {

    bool assignOversizedTcpFrame(
        ::Backend::IngressFrame& frame,
        std::vector<std::byte>&& payload) noexcept
    {
        auto* owned = new (std::nothrow) std::vector<std::byte>(std::move(payload));
        if (!owned) {
            return false;
        }
        const Common::Compat::span<const std::byte> bytes(owned->data(), owned->size());
        auto settler = [](void*, ::Backend::Settlement) noexcept { };
        auto deleter = [](void* raw) noexcept {
            delete static_cast<std::vector<std::byte>*>(raw);
        };
        frame.assign(bytes, ::Backend::Lease(owned, settler, deleter), ::Backend::PayloadFormat::Raw);
        return true;
    }

} // namespace

TcpInputChannel::TcpInputChannel(
    std::string name,
    std::string host,
    std::uint16_t port,
    std::unique_ptr<Framing::IFramingParser> parser,
    std::size_t receiveBufferSize,
    std::shared_ptr<Common::Memory::BufferPool> pool)
    : ::Backend::IInputChannel(std::move(name))
    , m_host(std::move(host))
    , m_port(port)
    , m_receiveBufferSize(receiveBufferSize)
    , m_parser(std::move(parser))
    , m_readBuffer(65536)
    , m_poolWindow(std::move(pool))
{
    if (!m_parser) {
        m_parser = std::make_unique<Framing::AutoFramingParser>();
    }
    ensureListening();
}

TcpInputChannel::~TcpInputChannel() = default;

TcpInputChannel::TcpInputChannel(TcpInputChannel&&) noexcept = default;
TcpInputChannel& TcpInputChannel::operator=(TcpInputChannel&&) noexcept = default;

bool TcpInputChannel::ensureListening()
{
    if (m_serverFd.isValid() && m_listening) {
        return true;
    }

    const auto now = std::chrono::steady_clock::now();
    if (m_lastBindAttempt != std::chrono::steady_clock::time_point { }
        && (now - m_lastBindAttempt) < std::chrono::milliseconds(500)) {
        return false;
    }
    m_lastBindAttempt = now;

    m_listening = bindAndListen();
    return m_listening;
}

bool TcpInputChannel::bindAndListen()
{
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        PROXY_LOG_ERROR("TcpInputChannel: Failed to create socket: {}", std::strerror(errno));
        return false;
    }
    m_serverFd.reset(fd);

    int opt = 1;
    ::setsockopt(m_serverFd.get(), SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    int rcvBuf = static_cast<int>(m_receiveBufferSize);
    ::setsockopt(m_serverFd.get(), SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));

    // Set non-blocking
    int flags = ::fcntl(m_serverFd.get(), F_GETFL, 0);
    ::fcntl(m_serverFd.get(), F_SETFL, flags | O_NONBLOCK);

    sockaddr_in addr { };
    addr.sin_family = AF_INET;
    addr.sin_port = htons(m_port);
    if (m_host.empty() || m_host == "0.0.0.0") {
        addr.sin_addr.s_addr = INADDR_ANY;
    } else {
        if (::inet_pton(AF_INET, m_host.c_str(), &addr.sin_addr) <= 0) {
            PROXY_LOG_ERROR("TcpInputChannel: Invalid address: {}", m_host);
            return false;
        }
    }

    if (::bind(m_serverFd.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) < 0) {
        PROXY_LOG_ERROR("TcpInputChannel: Failed to bind on {}:{}: {}", m_host, m_port, std::strerror(errno));
        return false;
    }

    if (::listen(m_serverFd.get(), 128) < 0) {
        PROXY_LOG_ERROR("TcpInputChannel: Failed to listen on {}:{}: {}", m_host, m_port, std::strerror(errno));
        return false;
    }

    PROXY_LOG_DEBUG("TcpInputChannel: Bound and listening on {}:{}", m_host, m_port);
    return true;
}

void TcpInputChannel::acceptConnection()
{
    if (!m_serverFd.isValid()) {
        return;
    }

    sockaddr_in clientAddr { };
    socklen_t clientLen = sizeof(clientAddr);
    int client = ::accept(m_serverFd.get(), reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
    if (client < 0) {
        return; // EWOULDBLOCK or EAGAIN
    }

    // Set non-blocking & TCP_NODELAY on client
    int flags = ::fcntl(client, F_GETFL, 0);
    ::fcntl(client, F_SETFL, flags | O_NONBLOCK);

    int nodelay = 1;
    ::setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

    // If we already had a client, replace it and reset parser
    m_clientFd.reset(client);
    if (m_parser) {
        m_parser->reset();
    }

    // Populate TcpMetadata for downstream routing / reply-to-origin
    m_clientMetadata = TcpMetadata { };
    m_clientMetadata.srcIp = clientAddr.sin_addr.s_addr;
    m_clientMetadata.srcPort = clientAddr.sin_port;

    sockaddr_in localAddr { };
    socklen_t localLen = sizeof(localAddr);
    if (::getsockname(client, reinterpret_cast<sockaddr*>(&localAddr), &localLen) == 0) {
        m_clientMetadata.dstIp = localAddr.sin_addr.s_addr;
        m_clientMetadata.dstPort = localAddr.sin_port;
    }

    char ipStr[INET_ADDRSTRLEN];
    ::inet_ntop(AF_INET, &clientAddr.sin_addr, ipStr, sizeof(ipStr));
    PROXY_LOG_DEBUG("TcpInputChannel: Accepted connection from {}:{}", std::string_view(ipStr), ntohs(clientAddr.sin_port));
}

void TcpInputChannel::pollAndRead(Timeout timeout)
{
    if (!m_serverFd.isValid()) {
        return;
    }

    acceptConnection();

    if (!m_clientFd.isValid()) {
        // Poll server for incoming client connection
        pollfd pfd { .fd = m_serverFd.get(), .events = POLLIN, .revents = 0 };
        int toMs = (timeout == Timeout::zero()) ? 0 : static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(timeout).count());
        if (::poll(&pfd, 1, toMs) <= 0 || !(pfd.revents & POLLIN)) {
            return;
        }
        acceptConnection();
        if (!m_clientFd.isValid()) {
            return;
        }
    }

    pollfd pfd { .fd = m_clientFd.get(), .events = POLLIN, .revents = 0 };
    int toMs = (timeout == Timeout::zero()) ? 0 : static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(timeout).count());
    int ret = ::poll(&pfd, 1, toMs);
    if (ret <= 0) {
        return;
    }

    if (pfd.revents & (POLLERR | POLLHUP)) {
        PROXY_LOG_DEBUG("TcpInputChannel: Client disconnected");
        m_clientFd.reset();
        return;
    }

    if (pfd.revents & POLLIN) {
        ssize_t bytesRead = ::recv(m_clientFd.get(), m_readBuffer.data(), m_readBuffer.size(), 0);
        if (bytesRead > 0) {
            m_parser->pushChunk(Common::Compat::span<const std::byte>(m_readBuffer.data(), static_cast<std::size_t>(bytesRead)));
        } else if (bytesRead == 0) {
            PROXY_LOG_DEBUG("TcpInputChannel: Client closed connection (EOF)");
            m_clientFd.reset();
        }
    }
}

Common::Net::BatchResult TcpInputChannel::receiveBatch(
    Common::Compat::span<::Backend::IngressFrame> frames,
    Timeout timeout)
{
    if (frames.empty()) {
        return Common::Net::BatchResult::err(Common::Net::ReceiveBatchFailure {
            .receivedCount = 0,
            .cause = Common::Net::ReceiveFailure { std::make_error_code(std::errc::invalid_argument) } });
    }

    if (!ensureListening()) {
        return Common::Net::BatchResult::err(Common::Net::ReceiveBatchFailure {
            .receivedCount = 0,
            .cause = Common::Net::ReceiveTimeout { } });
    }

    std::size_t received = 0;
    for (auto& frame : frames) {
        frame.reset();
        auto parsedFrame = m_parser->nextFrame();
        if (!parsedFrame) {
            pollAndRead(received == 0 ? timeout : Timeout::zero());
            parsedFrame = m_parser->nextFrame();
        }
        if (!parsedFrame) {
            break;
        }
        if (m_poolWindow.prepare(1) == 0) {
            break;
        }
        auto& staged = m_poolWindow[0];

        constexpr std::size_t preambleSize = sizeof(Backend::EnvelopeHeader) + sizeof(TcpMetadata);
        const std::size_t totalBytes = preambleSize + parsedFrame->payload.size();
        if (staged.writable.size() < totalBytes) {
            if (!assignOversizedTcpFrame(frame, std::move(parsedFrame->payload))) {
                return Common::Net::BatchResult::err(Common::Net::ReceiveBatchFailure {
                    .receivedCount = received,
                    .cause = Common::Net::ReceiveFailure { std::make_error_code(std::errc::no_buffer_space) } });
            }
            ++received;
            continue;
        }

        Backend::writeEnvelopeHeader(
            staged.writable,
            Backend::MetadataTraits<TcpMetadata>::protocol,
            static_cast<std::uint16_t>(sizeof(TcpMetadata)),
            static_cast<std::uint32_t>(parsedFrame->payload.size()));
        std::memcpy(staged.writable.data() + sizeof(Backend::EnvelopeHeader), &m_clientMetadata, sizeof(TcpMetadata));
        std::memcpy(staged.writable.data() + preambleSize, parsedFrame->payload.data(), parsedFrame->payload.size());

        m_poolWindow.assignFrame(0, frame, totalBytes, ::Backend::PayloadFormat::Enveloped);
        m_poolWindow.consumeFirst(1);
        ++received;
    }

    if (received == 0) {
        return Common::Net::BatchResult::err(Common::Net::ReceiveBatchFailure {
            .receivedCount = 0,
            .cause = Common::Net::ReceiveTimeout { } });
    }
    return Common::Net::BatchResult::ok(received);
}

int TcpInputChannel::getNativeSocket() const noexcept
{
    return m_serverFd.get();
}

const std::string& TcpInputChannel::getHost() const noexcept
{
    return m_host;
}

std::uint16_t TcpInputChannel::getPort() const noexcept
{
    return m_port;
}

bool TcpInputChannel::isListening() const noexcept
{
    return m_listening;
}

} // namespace Core::Net
