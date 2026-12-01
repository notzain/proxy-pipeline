#pragma once

#include "backend/channel/IOutputChannel.hpp"
#include "backend/message/EnvelopeHeader.hpp"
#include "backend/message/PayloadFormat.hpp"
#include "common/net/FlowController.hpp"
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

namespace Proxy::Backend::Shm {

class ShmRingBuffer;

/**
 * @brief Zero-copy output channel writing messages directly to a shared memory ring buffer.
 */
class ShmOutputChannel : public ::Backend::IOutputChannel {
public:
    /**
     * @brief Constructs a shared memory output channel.
     *
     * @param name Logical channel identifier.
     * @param destPath Shared memory destination file path.
     * @param capacity Number of ring buffer slots.
     */
    ShmOutputChannel(std::string name, std::string destPath, std::size_t capacity = 1024);
    ~ShmOutputChannel() override;

    using ::Backend::IOutputChannel::send;
    using ::Backend::IOutputChannel::sendBatch;
    using ::Backend::IOutputChannel::sendWithStatus;

    bool send(Common::Compat::span<const std::byte> message) override;
    ::Backend::ChannelSendStatus sendWithStatus(Common::Compat::span<const std::byte> message) override;
    ::Backend::ChannelSendStatus sendWithStatus(const ::Backend::MessageView& message) override;
    bool send(const ::Backend::MessageView& message) override;
    std::size_t sendBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages) override;
    std::size_t sendBatch(Common::Compat::span<const ::Backend::MessageView> messages) override;

    /**
     * @brief Checks if the underlying shared memory ring buffer is initialized.
     */
    [[nodiscard]] bool isValid() const noexcept;

private:
    ::Backend::ChannelSendStatus sendSpanWithStatus(
        Common::Compat::span<const std::byte> message,
        ::Backend::PayloadFormat format,
        std::uint64_t timestampNs = 0);

    ::Backend::ChannelSendStatus sendEnvelopedWithStatus(
        const ::Backend::MessageView& message);

    ::Backend::ChannelSendStatus sendStagedRefWithStatus(
        std::string_view stagedPath,
        std::size_t payloadSize,
        ::Backend::PayloadFormat format);

    std::string m_destPath;
    std::unique_ptr<ShmRingBuffer> m_ring;
    std::unique_ptr<Common::Net::FlowController> m_flowController;
    std::atomic<std::uint64_t> m_backpressureTimeoutCount { 0 };
};

} // namespace Proxy::Backend::Shm
