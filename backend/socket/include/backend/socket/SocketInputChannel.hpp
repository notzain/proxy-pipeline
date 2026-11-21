#pragma once

#include "backend/channel/IInputChannel.hpp"
#include "backend/memory/StagedPoolWindow.hpp"
#include "common/memory/BufferPool.hpp"
#include "common/net/ISocketPoller.hpp"
#include <cstdint>
#include <memory>
#include <string>

namespace Proxy::Backend::Socket {

using Common::Net::BatchResult;
using Common::Net::BytesResult;

/**
 * @brief Input channel for receiving UDP datagrams on a bound host and port.
 */
class SocketInputChannel : public ::Backend::IInputChannel {
public:
    SocketInputChannel(
        std::string name,
        std::string host,
        std::uint16_t port,
        std::shared_ptr<Common::Memory::BufferPool> pool = nullptr);
    ~SocketInputChannel() override;

    BytesResult receiveFrame(::Backend::IngressFrame& frame, Timeout timeout) override;
    BatchResult receiveBatch(
        Common::Compat::span<::Backend::IngressFrame> frames,
        Timeout timeout) override;

private:
    std::string m_host;
    std::uint16_t m_port;
    int m_socketFd { -1 };
    std::unique_ptr<Common::Net::ISocketPoller> m_poller;
    ::Backend::StagedPoolWindow<64> m_poolWindow;

    void closeSocket();
    void openAndBindSocket();
};

} // namespace Proxy::Backend::Socket
