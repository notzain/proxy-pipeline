#pragma once

#include "backend/channel/ChannelSendStatus.hpp"
#include "common/compat/Span.hpp"
#include <chrono>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>

namespace Backend {

class MessageView;

/**
 * @brief Abstract interface representing a message transmission channel.
 *
 * An output channel provides message transmission to an underlying transport endpoint
 * (e.g. writing files to a specific directory or sending UDP datagrams to a specific destination).
 * Parallel execution can call send() or sendBatch() concurrently on a shared output channel.
 * Implementations must support concurrent calls or callers must synchronize access.
 */
class IOutputChannel {
public:
    explicit IOutputChannel(std::string name = "");
    IOutputChannel(const IOutputChannel&) = default;
    IOutputChannel& operator=(const IOutputChannel&) = default;
    virtual ~IOutputChannel() = default;

    /**
     * @brief Gets the logical identifier or configuration name of this channel.
     */
    [[nodiscard]] std::string_view name() const noexcept;

    /**
     * @brief Signature of the callback invoked when backpressure transitions between throttled and clear.
     *
     * @param throttled True if downstream reached HighWatermarkReached; false if cleared to low watermark/normal.
     */
    using BackpressureListener = std::function<void(bool throttled)>;

    /**
     * @brief Registers a backpressure listener that the channel triggers autonomously upon watermark transitions.
     */
    void setBackpressureListener(BackpressureListener listener);

    /**
     * @brief Transmits a raw or pre-packed byte buffer through this output channel.
     *
     * @param message View of the byte buffer to transmit.
     * @return true If the message was successfully dispatched/written, false otherwise.
     */
    virtual bool send(Common::Compat::span<const std::byte> message) = 0;

    /**
     * @brief Transmits a raw or pre-packed byte buffer through this output channel with rich status feedback.
     *
     * Default implementation delegates to `send()` and maps true to Success and false to QueueFull/FatalError.
     * Transports supporting queue-depth monitoring override this to report HighWatermarkReached.
     *
     * @param message View of the byte buffer to transmit.
     * @return ChannelSendStatus indicating success, backpressure watermark status, or failure reason.
     */
    virtual ChannelSendStatus sendWithStatus(Common::Compat::span<const std::byte> message);

    /**
     * @brief Transmits an already-formed in-flight MessageView with rich status feedback.
     *
     * Default implementation extracts `message.rawBuffer()` and calls `sendWithStatus(span)`.
     */
    virtual ChannelSendStatus sendWithStatus(const MessageView& message);

    /**
     * @brief Transmits an already-formed in-flight MessageView through this output channel.
     *
     * Default implementation forwards `message.rawBuffer()`. Transports that own in-flight
     * message objects (e.g. VendorOutputChannel) override this to consume and forward the
     * underlying message instance directly, falling back to constructing a new message from
     * `message.payload()` if the instance was already consumed by an earlier send.
     *
     * @param message In-flight message view to forward.
     * @return true If the message was successfully dispatched, false if packing failed or the transport rejected it.
     */
    virtual bool send(const MessageView& message);

    /**
     * @brief Transmits a batch of raw byte buffers through this output channel.
     *
     * Transports may implement vectorized batch sending (e.g. ::sendmmsg on Linux)
     * to dispatch multiple datagrams in a single system call.
     * Default implementation iterates over send().
     *
     * @param messages View of message byte spans to transmit.
     * @return std::size_t Number of messages successfully dispatched.
     */
    virtual std::size_t sendBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages);

    /**
     * @brief Transmits a batch of in-flight MessageView instances through this output channel.
     *
     * Default implementation extracts `rawBuffer()` spans and delegates to the vectorized
     * byte-span `sendBatch()`. Transports that consume in-flight message objects override
     * this or delegate per-message to `send(const MessageView&)`.
     *
     * @param messages View of in-flight MessageView instances to transmit.
     * @return std::size_t Number of messages successfully dispatched.
     */
    virtual std::size_t sendBatch(Common::Compat::span<const MessageView> messages);

    /**
     * @brief Checks whether the downstream transport endpoint is ready to accept messages.
     *
     * Non-blocking probe. Buffering transports (SHM, File, InProc) and connectionless
     * transports (UDP) return true by default. Transports with kernel-verified listener
     * presence (e.g. UDS) override this to probe whether a live consumer is bound.
     */
    [[nodiscard]] virtual bool isReady() noexcept;

    /**
     * @brief Polls `isReady()` until the downstream endpoint is ready or `timeout` expires.
     *
     * @param timeout Maximum duration to wait.
     * @return true If the channel became ready before `timeout` elapsed, false otherwise.
     */
    [[nodiscard]] virtual bool waitUntilReady(std::chrono::milliseconds timeout) noexcept;

protected:
    IOutputChannel(IOutputChannel&&) noexcept = default;
    IOutputChannel& operator=(IOutputChannel&&) noexcept = default;

    /**
     * @brief Helper invoked by subclasses when their send or queue status changes.
     */
    void notifyBackpressure(bool throttled) noexcept;

private:
    std::string m_name;
    BackpressureListener m_backpressureListener;
};

} // namespace Backend
