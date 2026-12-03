#pragma once

#include "backend/channel/IOutputChannel.hpp"
#include "common/compat/Span.hpp"
#include <atomic>
#include <mutex>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>

namespace Proxy::Backend::Uds {

/**
 * @brief Output channel transmitting `UdsStreamHeader`-framed messages over a `SOCK_STREAM` UDS socket.
 *
 * Supports arbitrary payload sizes (up to 4 GiB) on both macOS and Linux, and automatically
 * reconnects if the receiving peer restarts.
 */
class UdsStreamOutputChannel : public ::Backend::IOutputChannel {
public:
    UdsStreamOutputChannel(std::string name, std::string destPath);
    ~UdsStreamOutputChannel() override;

    using ::Backend::IOutputChannel::send;
    using ::Backend::IOutputChannel::sendBatch;

    bool send(Common::Compat::span<const std::byte> message) override;
    std::size_t sendBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages) override;
    [[nodiscard]] bool isReady() noexcept override;

private:
    std::string m_destPath;
    sockaddr_un m_destAddr { };
    int m_socketFd { -1 };
    std::atomic<bool> m_connected { false };
    std::mutex m_sendMutex;

    void closeSocketLocked() noexcept;
    bool openAndConnectLocked();
    bool writeFrameLocked(Common::Compat::span<const std::byte> message);
};

} // namespace Proxy::Backend::Uds
