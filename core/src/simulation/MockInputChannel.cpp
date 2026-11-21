#include "core/simulation/MockInputChannel.hpp"
#include "backend/message/EnvelopeHeader.hpp"
#include "common/memory/ByteView.hpp"
#include "core/simulation/SimulationClock.hpp"
#include <algorithm>
#include <cstring>
#include <system_error>
#include <thread>

namespace Core::Simulation {

MockInputChannel::MockInputChannel(
    std::string name,
    const SimulationClock* clock,
    std::shared_ptr<Common::Memory::BufferPool> pool)
    : ::Backend::IInputChannel(std::move(name))
    , m_clock(clock)
    , m_poolWindow(std::move(pool))
{
}

MockInputChannel::MockInputChannel(const SimulationClock* clock)
    : MockInputChannel("", clock)
{
}

MockInputChannel::~MockInputChannel() = default;

void MockInputChannel::pushMessage(Common::Compat::span<const std::byte> data, std::uint64_t scheduledTimeNs)
{
    std::lock_guard lock(m_mutex);
    TimedMessage msg;
    msg.scheduledTimeNs = scheduledTimeNs;
    msg.data.assign(data.begin(), data.end());
    m_queue.push_back(std::move(msg));
}

void MockInputChannel::pushMessage(std::string_view text, std::uint64_t scheduledTimeNs)
{
    pushMessage(Common::Memory::ByteView(text), scheduledTimeNs);
}

void MockInputChannel::clear()
{
    std::lock_guard lock(m_mutex);
    m_queue.clear();
}

void MockInputChannel::setClock(const SimulationClock* clock) noexcept
{
    m_clock = clock;
}

std::size_t MockInputChannel::pendingCount() const
{
    std::lock_guard lock(m_mutex);
    return m_queue.size();
}

void MockInputChannel::pauseIngress() noexcept
{
    m_paused.store(true, std::memory_order_release);
}

void MockInputChannel::resumeIngress() noexcept
{
    m_paused.store(false, std::memory_order_release);
}

bool MockInputChannel::isIngressPaused() const noexcept
{
    return m_paused.load(std::memory_order_acquire);
}

bool MockInputChannel::isReady(const TimedMessage& msg) const
{
    if (m_paused.load(std::memory_order_acquire)) {
        return false;
    }
    if (msg.scheduledTimeNs == 0 || !m_clock) {
        return true;
    }
    return m_clock->nowNs() >= msg.scheduledTimeNs;
}

Common::Net::BytesResult MockInputChannel::receiveFrame(::Backend::IngressFrame& frame, Timeout timeout)
{
    frame.reset();
    auto startTime = std::chrono::steady_clock::now();

    while (true) {
        {
            std::lock_guard lock(m_mutex);
            if (!m_queue.empty() && isReady(m_queue.front())) {
                if (m_poolWindow.prepare(1) == 0) {
                    return BytesResult::err(Common::Net::ReceiveTimeout { });
                }
                auto& staged = m_poolWindow[0];
                const auto& data = m_queue.front().data;
                if (data.size() > staged.writable.size() || data.size() > ::Backend::MaxEnvelopeFrameBytes) {
                    m_queue.pop_front();
                    return BytesResult::err(
                        Common::Net::ReceiveFailure { std::make_error_code(std::errc::message_size) });
                }
                const std::size_t copyLen = data.size();
                std::memcpy(staged.writable.data(), data.data(), copyLen);
                frame.assign(staged.writable.subspan(0, copyLen), std::move(staged.lease), ::Backend::PayloadFormat::Enveloped);
                m_poolWindow.consumeFirst(1);
                m_queue.pop_front();
                return BytesResult::ok(copyLen);
            }
        }

        if (timeout.count() <= 0) {
            break;
        }

        auto elapsed = std::chrono::duration_cast<Timeout>(std::chrono::steady_clock::now() - startTime);
        if (elapsed >= timeout) {
            break;
        }

        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }

    return BytesResult::err(Common::Net::ReceiveTimeout { });
}

Common::Net::BatchResult MockInputChannel::receiveBatch(
    Common::Compat::span<::Backend::IngressFrame> frames,
    Timeout timeout)
{
    if (frames.empty()) {
        return BatchResult::err({ 0, Common::Net::ReceiveFailure { std::make_error_code(std::errc::invalid_argument) } });
    }

    auto startTime = std::chrono::steady_clock::now();
    std::size_t drained = 0;
    std::size_t validCount = 0;
    bool oversized = false;

    while (true) {
        {
            std::lock_guard lock(m_mutex);
            const std::size_t batchSize = m_poolWindow.prepare(frames.size());
            while (drained < batchSize && !m_queue.empty() && isReady(m_queue.front())) {
                const auto& item = m_queue.front();
                if (item.data.size() > m_poolWindow[validCount].writable.size()
                    || item.data.size() > ::Backend::MaxEnvelopeFrameBytes) {
                    frames[drained].reset();
                    oversized = true;
                } else {
                    const std::size_t copyLen = item.data.size();
                    std::memcpy(m_poolWindow[validCount].writable.data(), item.data.data(), copyLen);
                    frames[drained].assign(
                        m_poolWindow[validCount].writable.subspan(0, copyLen),
                        std::move(m_poolWindow[validCount].lease),
                        ::Backend::PayloadFormat::Enveloped);
                    ++validCount;
                }
                drained++;
                m_queue.pop_front();
            }
            m_poolWindow.consumeFirst(validCount);
        }

        if (drained > 0 || timeout.count() <= 0) {
            break;
        }

        auto elapsed = std::chrono::duration_cast<Timeout>(std::chrono::steady_clock::now() - startTime);
        if (elapsed >= timeout) {
            break;
        }

        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }

    return drained > 0
        ? (oversized
                  ? BatchResult::err(
                        { drained, Common::Net::ReceiveFailure { std::make_error_code(std::errc::message_size) } })
                  : BatchResult::ok(drained))
        : BatchResult::err({ 0, Common::Net::ReceiveTimeout { } });
}

} // namespace Core::Simulation
