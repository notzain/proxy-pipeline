#pragma once

#include "backend/channel/IInputChannel.hpp"
#include "backend/memory/StagedPoolWindow.hpp"
#include "common/memory/BufferPool.hpp"
#include <memory>
#include <string>

namespace Proxy::Backend::Sim {

using Common::Net::BatchResult;
using Common::Net::BytesResult;

/**
 * @brief Simulation input channel supporting IPC ingestion and event emission.
 */
class SimInputChannel : public ::Backend::IInputChannel {
public:
    SimInputChannel(
        std::string channelName,
        std::string socketPath,
        std::string eventHost,
        int eventPort,
        std::string handlerName,
        std::shared_ptr<Common::Memory::BufferPool> pool = nullptr);

    ~SimInputChannel() override;

    BytesResult receiveFrame(::Backend::IngressFrame& frame, Timeout timeout) override;
    BatchResult receiveBatch(
        Common::Compat::span<::Backend::IngressFrame> frames,
        Timeout timeout) override;

private:
    void emitEvent(Common::Compat::span<const std::byte> payload, std::string_view status);

    std::string m_channelName;
    std::string m_socketPath;
    std::string m_eventHost;
    int m_eventPort { 8092 };
    std::string m_handlerName;

    int m_serverFd { -1 };
    int m_eventFd { -1 };
    ::Backend::StagedPoolWindow<64> m_poolWindow;
};

} // namespace Proxy::Backend::Sim
