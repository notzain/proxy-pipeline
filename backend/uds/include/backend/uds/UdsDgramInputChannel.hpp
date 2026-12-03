#pragma once

#include "backend/channel/IInputChannel.hpp"
#include "backend/memory/StagedPoolWindow.hpp"
#include "common/memory/BufferPool.hpp"
#include "common/net/ISocketPoller.hpp"
#include <memory>
#include <string>

namespace Proxy::Backend::Uds {

using Common::Net::BatchResult;
using Common::Net::BytesResult;

/**
 * @brief Input channel receiving datagrams on a bound `SOCK_DGRAM` Unix Domain Socket.
 */
class UdsDgramInputChannel : public ::Backend::IInputChannel {
public:
    UdsDgramInputChannel(
        std::string name,
        std::string socketPath,
        std::shared_ptr<Common::Memory::BufferPool> pool = nullptr);
    ~UdsDgramInputChannel() override;

    BatchResult receiveBatch(
        Common::Compat::span<::Backend::IngressFrame> frames,
        Timeout timeout) override;

private:
    std::string m_socketPath;
    int m_socketFd { -1 };
    std::unique_ptr<Common::Net::ISocketPoller> m_poller;
    ::Backend::StagedPoolWindow<64> m_poolWindow;

    void closeSocket();
    void openAndBindSocket();
};

} // namespace Proxy::Backend::Uds
