#include "backend/net/PooledSocketReceive.hpp"
#include "backend/message/EnvelopeHeader.hpp"
#include <algorithm>
#include <array>
#include <system_error>
#include <utility>

namespace Backend {

Common::Net::BatchResult receivePooledSocketBatch(
    int socketFd,
    Common::Net::ISocketPoller* poller,
    StagedPoolWindow<64>& poolWindow,
    Common::Compat::span<IngressFrame> frames,
    std::chrono::milliseconds timeout)
{
    if (frames.empty()) {
        return Common::Net::BatchResult::err(Common::Net::ReceiveBatchFailure {
            0, Common::Net::ReceiveFailure { std::make_error_code(std::errc::invalid_argument) } });
    }

    if (!poller) {
        return Common::Net::BatchResult::err(Common::Net::ReceiveBatchFailure {
            0, Common::Net::ReceiveFailure { std::make_error_code(std::errc::not_connected) } });
    }

    // Stage only the delta needed to reach `requested`; unconsumed slots remain staged across
    // timeouts/partial batches, avoiding BufferPool CAS churn on empty polls.
    constexpr std::size_t MaxBatch = 64;
    const std::size_t requested = std::min(frames.size(), MaxBatch);
    const std::size_t batchSize = poolWindow.prepare(requested);
    if (batchSize == 0) {
        return Common::Net::BatchResult::err(Common::Net::ReceiveBatchFailure {
            0, Common::Net::ReceiveTimeout { } });
    }

    std::array<Common::Net::PollerBufferSlot, MaxBatch> pollerSlots;
    for (std::size_t i = 0; i < batchSize; ++i) {
        frames[i].reset();
        const auto receiveBuffer = poolWindow[i].writable.first(
            std::min(poolWindow[i].writable.size(), MaxEnvelopeFrameBytes));
        pollerSlots[i] = Common::Net::PollerBufferSlot { receiveBuffer, 0 };
    }

    auto result = poller->receiveBatch(
        socketFd,
        Common::Compat::span<Common::Net::PollerBufferSlot>(pollerSlots.data(), batchSize),
        timeout);

    const std::size_t receivedCount = result.isOk() ? result.unwrap() : result.unwrapErr().receivedCount;
    for (std::size_t i = 0; i < receivedCount; ++i) {
        poolWindow.assignFrame(i, frames[i], pollerSlots[i].size, PayloadFormat::Enveloped);
    }
    poolWindow.consumeFirst(receivedCount);

    return result;
}

} // namespace Backend
