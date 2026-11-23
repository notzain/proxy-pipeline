#pragma once

#include "backend/message/IngressFrame.hpp"
#include "common/compat/Span.hpp"
#include "common/net/ReceiveResult.hpp"
#include <atomic>
#include <chrono>
#include <cstddef>
#include <string>
#include <string_view>

namespace Backend {

/**
 * @brief Abstract interface representing a message reception channel.
 *
 * An input channel provides message ingestion from an underlying transport endpoint
 * (e.g. watching a specific directory, listening on a UDP/UDS socket, or draining an SHM/Vendor ring).
 * Every received message is emitted as a zero-copy `IngressFrame` pairing a read-only byte span
 * with a `FrameBacking` (`PooledFrameBacking` or `LeasedFrameBacking`/`Lease`) that recycles or
 * settles the underlying transport/pool memory when the handler completes.
 *
 * Built-in execution strategies poll each registered input channel from a single thread.
 * Callers that invoke receive methods from other threads must provide their own synchronization.
 */
class IInputChannel {
public:
    using Timeout = std::chrono::milliseconds;
    using BytesResult = Common::Net::BytesResult;
    using BatchResult = Common::Net::BatchResult;

    explicit IInputChannel(std::string name = "");
    IInputChannel(const IInputChannel&);
    IInputChannel& operator=(const IInputChannel&);
    virtual ~IInputChannel() = default;

    /**
     * @brief Gets the logical identifier or configuration name of this channel.
     */
    [[nodiscard]] std::string_view name() const noexcept;

    /**
     * @brief Convenience wrapper receiving one zero-copy message frame via `receiveBatch()`.
     *
     * @param frame Target frame populated with the received payload view, format, and ownership lease.
     * @param timeout Maximum duration to wait for data.
     * @return A typed result distinguishing data byte count, timeout, closure, and channel errors.
     */
    BytesResult receiveFrame(IngressFrame& frame, Timeout timeout);

    /**
     * @brief Drains a batch of incoming messages into `IngressFrame` descriptors.
     *
     * Enables vectorized multi-datagram draining (`recvmmsg` on Linux, speculative non-blocking drain on POSIX/macOS,
     * or lock-free ring draining on SHM/InProc).
     *
     * @param frames Target frame descriptors to populate.
     * @param timeout Timeout for the initial message wait if no data is currently ready.
     * @return A typed result containing the number of frames received or the reason no data was received.
     */
    virtual BatchResult receiveBatch(
        Common::Compat::span<IngressFrame> frames,
        Timeout timeout)
        = 0;

    /**
     * @brief Signals this input channel to pause message ingestion from the underlying transport.
     *
     * Invoked when downstream channels or processing queues reach high watermark saturation.
     * Channels supporting selective ingress polling (e.g. sockets or file watchers) suspend reading.
     */
    virtual void pauseIngress() noexcept;

    /**
     * @brief Signals this input channel to resume message ingestion.
     *
     * Invoked when downstream queues drain below the low watermark threshold.
     */
    virtual void resumeIngress() noexcept;

    /**
     * @brief Returns true if this input channel's ingress is currently suspended due to backpressure.
     */
    [[nodiscard]] virtual bool isIngressPaused() const noexcept;

protected:
    IInputChannel(IInputChannel&&) noexcept;
    IInputChannel& operator=(IInputChannel&&) noexcept;

private:
    std::string m_name;
    std::atomic<bool> m_ingressPaused { false };
};

} // namespace Backend
