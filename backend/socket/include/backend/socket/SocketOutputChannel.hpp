#pragma once

#include "backend/channel/IOutputChannel.hpp"
#include "common/compat/Span.hpp"
#include "common/net/SocketAddress.hpp"
#include <atomic>
#include <cstdint>
#include <string>

namespace Proxy::Backend::Socket {

/**
 * @brief Output channel for transmitting UDP datagrams to a destination host and port.
 */
class SocketOutputChannel : public ::Backend::IOutputChannel {
public:
    SocketOutputChannel(std::string name, std::string destHost, std::uint16_t destPort);
    ~SocketOutputChannel() override;

    using ::Backend::IOutputChannel::send;
    using ::Backend::IOutputChannel::sendBatch;

    bool send(Common::Compat::span<const std::byte> message) override;
    std::size_t sendBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages) override;

private:
    std::string m_destHost;
    std::uint16_t m_destPort;
    Common::Net::SocketAddress m_destAddr;
    int m_socketFd { -1 };
    std::atomic<bool> m_connected { false };
    std::atomic<std::uint64_t> m_sendFailureCount { 0 };

    void closeSocket();
    void openSocket();
};

} // namespace Proxy::Backend::Socket
