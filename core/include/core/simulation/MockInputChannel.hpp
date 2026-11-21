#pragma once

#include "backend/channel/IInputChannel.hpp"
#include "backend/memory/StagedPoolWindow.hpp"
#include "common/compat/Span.hpp"
#include "common/memory/BufferPool.hpp"
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace Core::Simulation {

using Common::Net::BatchResult;
using Common::Net::BytesResult;

class SimulationClock;

/**
 * @brief Represents a scheduled envelope or payload inside MockInputChannel.
 */
struct TimedMessage {
    std::uint64_t scheduledTimeNs { 0 }; ///< Virtual timestamp when message becomes available (0 = immediately)
    std::vector<std::byte> data; ///< Serialized MessageEnvelope or raw payload
};

/**
 * @brief Mock implementation of Backend::IInputChannel for deterministic simulation and replays.
 *
 * Implements receiveFrame() and receiveBatch() with support for:
 *  - Deterministic Virtual Clock integration (only returns messages where scheduledTimeNs <= clock.nowNs())
 *  - Queue preloading from memory, vectors, or PCAP streams
 *  - Vectorized batch draining
 */
class MockInputChannel : public ::Backend::IInputChannel {
public:
    explicit MockInputChannel(
        std::string name = "",
        const SimulationClock* clock = nullptr,
        std::shared_ptr<Common::Memory::BufferPool> pool = nullptr);
    explicit MockInputChannel(const SimulationClock* clock);
    ~MockInputChannel() override;

    /**
     * @brief Pushes a message into the mock queue.
     * @param data Serialized bytes.
     * @param scheduledTimeNs When the message becomes visible (0 = immediate).
     */
    void pushMessage(Common::Compat::span<const std::byte> data, std::uint64_t scheduledTimeNs = 0);

    /**
     * @brief Pushes an ASCII/string payload into the mock queue.
     */
    void pushMessage(std::string_view text, std::uint64_t scheduledTimeNs = 0);

    /**
     * @brief Clears all queued messages.
     */
    void clear();

    /**
     * @brief Sets or updates the simulation clock reference.
     */
    void setClock(const SimulationClock* clock) noexcept;

    /**
     * @brief Returns number of pending messages in the mock channel.
     */
    [[nodiscard]] std::size_t pendingCount() const;

    // Backend::IInputChannel backpressure flow-control implementation
    void pauseIngress() noexcept override;
    void resumeIngress() noexcept override;
    [[nodiscard]] bool isIngressPaused() const noexcept override;

    // Backend::IInputChannel interface implementation
    Common::Net::BytesResult receiveFrame(::Backend::IngressFrame& frame, Timeout timeout) override;
    Common::Net::BatchResult receiveBatch(
        Common::Compat::span<::Backend::IngressFrame> frames,
        Timeout timeout) override;

private:
    [[nodiscard]] bool isReady(const TimedMessage& msg) const;

    const SimulationClock* m_clock { nullptr };
    mutable std::mutex m_mutex;
    std::deque<TimedMessage> m_queue;
    std::atomic<bool> m_paused { false };
    ::Backend::StagedPoolWindow<64> m_poolWindow;
};

} // namespace Core::Simulation
