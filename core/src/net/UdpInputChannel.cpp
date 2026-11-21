#include "core/net/UdpInputChannel.hpp"
#include "backend/message/EnvelopeHeader.hpp"
#include "common/io/WireFormat.hpp"
#include "common/net/ISocketPoller.hpp"
#include "common/net/SocketAddress.hpp"
#include "core/net/UdpMetadata.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <netinet/in.h>
#include <sys/socket.h>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace Core::Net {

namespace {

    constexpr std::size_t EnvelopePreambleSize = sizeof(Backend::EnvelopeHeader) + sizeof(Core::Net::UdpMetadata);

    /**
     * @brief Writes the 18-byte envelope header and UdpMetadata preamble into destination.
     *
     * Automatically stamps current UTC time (system_clock since UNIX epoch) via writeEnvelopeHeader.
     *
     * @param destination Target buffer span to receive the preamble.
     * @param payloadSize Length of the incoming datagram payload.
     * @param clientAddr Source socket address of the remote sender.
     * @param boundAddr Local bound socket address receiving the packet.
     */
    void writeEnvelopePreamble(
        Common::Compat::span<std::byte> destination,
        std::size_t payloadSize,
        const Common::Net::SocketAddress& clientAddr,
        const Common::Net::SocketAddress& boundAddr)
    {
        Backend::writeEnvelopeHeader(
            destination,
            Backend::MetadataTraits<Core::Net::UdpMetadata>::protocol,
            static_cast<std::uint16_t>(sizeof(Core::Net::UdpMetadata)),
            static_cast<std::uint32_t>(payloadSize));

        Core::Net::UdpMetadata meta { };
        meta.srcPort = clientAddr.portNet();
        meta.dstPort = boundAddr.portNet();
        if (clientAddr.family() == Common::Net::AddressFamily::Ipv6) {
            meta.addressFamily = 6;
            std::memcpy(meta.srcIpv6, clientAddr.ipv6Bytes(), sizeof(meta.srcIpv6));
        } else {
            meta.addressFamily = 4;
            meta.srcIp = clientAddr.ipv4Net();
        }
        if (boundAddr.family() == Common::Net::AddressFamily::Ipv6) {
            std::memcpy(meta.dstIpv6, boundAddr.ipv6Bytes(), sizeof(meta.dstIpv6));
        } else {
            meta.dstIp = boundAddr.ipv4Net();
        }

        std::memcpy(destination.data() + sizeof(Backend::EnvelopeHeader), &meta, sizeof(Core::Net::UdpMetadata));
    }

} // namespace

UdpInputChannel::UdpInputChannel(
    std::string name,
    std::string host,
    std::uint16_t port,
    std::size_t receiveBufferSize,
    std::shared_ptr<Common::Memory::BufferPool> pool)
    : ::Backend::IInputChannel(std::move(name))
    , m_host(std::move(host))
    , m_port(port)
    , m_receiveBufferSize(receiveBufferSize)
    , m_poller(::Common::Net::createSocketPoller())
    , m_poolWindow(std::move(pool))
{
    openAndBindSocket();
}

UdpInputChannel::UdpInputChannel(std::string host, std::uint16_t port, std::size_t receiveBufferSize)
    : UdpInputChannel("udp_ingress", std::move(host), port, receiveBufferSize)
{
}

UdpInputChannel::~UdpInputChannel() = default;

UdpInputChannel::UdpInputChannel(UdpInputChannel&& other) noexcept
    : ::Backend::IInputChannel(std::move(other))
    , m_host(std::move(other.m_host))
    , m_port(other.m_port)
    , m_receiveBufferSize(other.m_receiveBufferSize)
    , m_socketFd(std::move(other.m_socketFd))
    , m_boundAddr(other.m_boundAddr)
    , m_poller(std::move(other.m_poller))
    , m_poolWindow(std::move(other.m_poolWindow))
{
}

UdpInputChannel& UdpInputChannel::operator=(UdpInputChannel&& other) noexcept
{
    if (this != &other) {
        ::Backend::IInputChannel::operator=(std::move(other));
        m_host = std::move(other.m_host);
        m_port = other.m_port;
        m_receiveBufferSize = other.m_receiveBufferSize;
        m_socketFd = std::move(other.m_socketFd);
        m_boundAddr = other.m_boundAddr;
        m_poller = std::move(other.m_poller);
        m_poolWindow = std::move(other.m_poolWindow);
    }
    return *this;
}

void UdpInputChannel::closeSocket()
{
    m_socketFd.reset();
}

void UdpInputChannel::openAndBindSocket()
{
    closeSocket();

    if (m_host == "0.0.0.0" || m_host.empty()) {
        m_boundAddr = Common::Net::SocketAddress::fromIpv4Net(INADDR_ANY, htons(m_port));
    } else if (m_host == "::") {
        in6_addr any6 = IN6ADDR_ANY_INIT;
        m_boundAddr = Common::Net::SocketAddress::fromIpv6Net(reinterpret_cast<const std::uint8_t*>(&any6), htons(m_port));
    } else {
        m_boundAddr = Common::Net::SocketAddress::fromString(m_host, m_port);
    }

    const int domain = (m_boundAddr.family() == Common::Net::AddressFamily::Ipv6) ? AF_INET6 : AF_INET;
    m_socketFd.reset(::socket(domain, SOCK_DGRAM, 0));
    if (!m_socketFd) {
        PROXY_LOG_ERROR("Failed to create UDP socket: {errorMessage}", std::strerror(errno));
        return;
    }

    int reuse = 1;
    ::setsockopt(m_socketFd.get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
#ifdef SO_REUSEPORT
    ::setsockopt(m_socketFd.get(), SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse));
#endif

    int rcvbuf = static_cast<int>(m_receiveBufferSize);
    ::setsockopt(m_socketFd.get(), SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    sockaddr_storage ss { };
    std::size_t nativeLen = m_boundAddr.toNative(&ss, sizeof(ss));
    if (nativeLen == 0 || ::bind(m_socketFd.get(), reinterpret_cast<sockaddr*>(&ss), static_cast<socklen_t>(nativeLen)) < 0) {
        PROXY_LOG_ERROR("Failed to bind UDP socket to {host}:{port} ({errorMessage})", m_host, m_port, std::strerror(errno));
        closeSocket();
        return;
    }

    PROXY_LOG_INFO("Bound and listening on UDP {host}:{port}", m_host, m_port);
}

Common::Net::BytesResult UdpInputChannel::receiveFrame(::Backend::IngressFrame& frame, Timeout timeout)
{
    frame.reset();
    if (!m_socketFd) {
        openAndBindSocket();
        if (!m_socketFd) {
            return BytesResult::err(Common::Net::ReceiveFailure { std::make_error_code(std::errc::bad_file_descriptor) });
        }
    }

    if (!m_poller) {
        return BytesResult::err(Common::Net::ReceiveFailure { std::make_error_code(std::errc::not_connected) });
    }

    if (m_poolWindow.prepare(1) == 0) {
        return BytesResult::err(Common::Net::ReceiveTimeout { });
    }
    auto& staged = m_poolWindow[0];
    const auto destination = staged.writable;
    if (destination.size() <= EnvelopePreambleSize) {
        return BytesResult::err(Common::Net::ReceiveFailure { std::make_error_code(std::errc::invalid_argument) });
    }

    Common::Net::SocketAddress clientAddr;
    const std::size_t frameSize = std::min(destination.size(), Backend::MaxEnvelopeFrameBytes);
    Common::Net::BytesResult receiveResult = m_poller->receive(
        m_socketFd.get(),
        destination.subspan(EnvelopePreambleSize, frameSize - EnvelopePreambleSize),
        timeout,
        &clientAddr);

    if (!receiveResult.isOk()) {
        return receiveResult;
    }

    const std::size_t totalBytes = EnvelopePreambleSize + receiveResult.unwrap();
    writeEnvelopePreamble(destination, receiveResult.unwrap(), clientAddr, m_boundAddr);
    frame.assign(destination.subspan(0, totalBytes), std::move(staged.lease), ::Backend::PayloadFormat::Enveloped);
    m_poolWindow.consumeFirst(1);
    return BytesResult::ok(totalBytes);
}

Common::Net::BatchResult UdpInputChannel::receiveBatch(
    Common::Compat::span<::Backend::IngressFrame> frames,
    Timeout timeout)
{
    if (!m_socketFd) {
        openAndBindSocket();
        if (!m_socketFd) {
            return BatchResult::err({ 0, Common::Net::ReceiveFailure { std::make_error_code(std::errc::bad_file_descriptor) } });
        }
    }

    if (frames.empty()) {
        return BatchResult::err({ 0, Common::Net::ReceiveFailure { std::make_error_code(std::errc::invalid_argument) } });
    }
    if (!m_poller) {
        return BatchResult::err({ 0, Common::Net::ReceiveFailure { std::make_error_code(std::errc::not_connected) } });
    }

    constexpr std::size_t MaxBatch = 32;
    const std::size_t requested = std::min(frames.size(), MaxBatch);
    const std::size_t batchSize = m_poolWindow.prepare(requested);
    if (batchSize == 0) {
        return BatchResult::err({ 0, Common::Net::ReceiveTimeout { } });
    }

    std::array<Common::Net::PollerBufferSlot, MaxBatch> payloadSlots;
    std::array<Common::Net::SocketAddress, MaxBatch> clientAddrs;

    for (std::size_t i = 0; i < batchSize; ++i) {
        frames[i].reset();
        const auto dest = m_poolWindow[i].writable;
        if (dest.size() <= EnvelopePreambleSize) {
            return BatchResult::err({ 0, Common::Net::ReceiveFailure { std::make_error_code(std::errc::invalid_argument) } });
        }
        const std::size_t frameSize = std::min(dest.size(), Backend::MaxEnvelopeFrameBytes);
        payloadSlots[i] = Common::Net::PollerBufferSlot {
            dest.subspan(EnvelopePreambleSize, frameSize - EnvelopePreambleSize),
            0
        };
    }

    Common::Net::BatchResult result = m_poller->receiveBatch(
        m_socketFd.get(),
        Common::Compat::span<Common::Net::PollerBufferSlot>(payloadSlots.data(), batchSize),
        timeout,
        Common::Compat::span<Common::Net::SocketAddress>(clientAddrs.data(), batchSize));

    const std::size_t receivedCount = result.isOk() ? result.unwrap() : result.unwrapErr().receivedCount;
    for (std::size_t i = 0; i < receivedCount; ++i) {
        if (payloadSlots[i].truncated) {
            frames[i].reset();
            continue;
        }
        const auto dest = m_poolWindow[i].writable;
        const std::size_t totalBytes = EnvelopePreambleSize + payloadSlots[i].size;
        writeEnvelopePreamble(dest, payloadSlots[i].size, clientAddrs[i], m_boundAddr);
        frames[i].assign(
            dest.subspan(0, totalBytes),
            std::move(m_poolWindow[i].lease),
            ::Backend::PayloadFormat::Enveloped);
    }
    m_poolWindow.consumeFirst(receivedCount);

    return result;
}

int UdpInputChannel::getNativeSocket() const noexcept
{
    return m_socketFd.get();
}

const std::string& UdpInputChannel::getHost() const noexcept
{
    return m_host;
}

std::uint16_t UdpInputChannel::getPort() const noexcept
{
    return m_port;
}

} // namespace Core::Net
