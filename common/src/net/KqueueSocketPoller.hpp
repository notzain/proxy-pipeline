#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)

#pragma once

#include "common/io/UniqueFd.hpp"
#include "common/net/ISocketPoller.hpp"

namespace Common::Net {

/**
 * @brief kqueue-based event driver for BSD and macOS systems.
 */
class KqueueSocketPoller : public ISocketPoller {
public:
    KqueueSocketPoller();
    ~KqueueSocketPoller() override = default;

    KqueueSocketPoller(const KqueueSocketPoller&) = delete;
    KqueueSocketPoller& operator=(const KqueueSocketPoller&) = delete;
    KqueueSocketPoller(KqueueSocketPoller&&) = delete;
    KqueueSocketPoller& operator=(KqueueSocketPoller&&) = delete;

    BytesResult receive(
        int socketFd,
        Common::Compat::span<std::byte> destination,
        Timeout timeout,
        SocketAddress* outSourceAddress = nullptr) override;
    BatchResult receiveBatch(
        int socketFd,
        Common::Compat::span<PollerBufferSlot> slots,
        Timeout timeout,
        Common::Compat::span<SocketAddress> outSourceAddresses = { }) override;

private:
    Common::Io::UniqueFd m_kqueueFd;
    int m_lastSocketFd { -1 };

    void detachPreviousSocket(int nextSocketFd) noexcept;
};

} // namespace Common::Net

#endif // __APPLE__ || BSD
