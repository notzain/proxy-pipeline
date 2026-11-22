#include "core/threading/SequentialStrategy.hpp"
#include "MessageDispatcher.hpp"
#include "backend/message/IngressFrame.hpp"
#include "common/compat/Span.hpp"
#include "core/handler/IHandler.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <thread>

namespace Core::Threading {

SequentialStrategy::SequentialStrategy(std::size_t maxBatchSize) noexcept
    : m_maxBatchSize(std::clamp<std::size_t>(maxBatchSize, 1, DefaultMaxBatchSize))
{
}

SequentialStrategy::~SequentialStrategy()
{
    stop();
    wait();
}

void SequentialStrategy::start(Handler::IHandler& handler)
{
    m_running.store(true, std::memory_order_release);
    constexpr Handler::IHandler::Timeout channelTimeout { 50 };

    const auto channelCount = handler.inputChannelCount();
    const auto batchLimit = m_maxBatchSize;
    PROXY_LOG_INFO("Starting sequential loop", channelCount);

    m_workerThread = Common::Compat::jthread([this, &handler, channelCount, batchLimit, channelTimeout](Common::Compat::stop_token stoken) {
        std::array<::Backend::IngressFrame, DefaultMaxBatchSize> frames;
        std::size_t invalidEnvelopeCount = 0;

        while (!stoken.stop_requested() && m_running.load(std::memory_order_acquire)) {
            handler.forEachInputChannel([&](::Backend::IInputChannel& channel) {
                if (stoken.stop_requested() || !m_running.load(std::memory_order_acquire)) {
                    return;
                }

                const auto outcome = Detail::pollChannelBatch(
                    channel,
                    Common::Compat::span<::Backend::IngressFrame>(frames.data(), batchLimit),
                    channelTimeout);

                if (outcome.receivedCount > 0) {
                    Detail::dispatchFrames(
                        handler,
                        channel.name(),
                        Common::Compat::span<const ::Backend::IngressFrame>(frames.data(), outcome.receivedCount),
                        invalidEnvelopeCount,
                        nullptr);
                }

                if (!outcome.keepRunning) {
                    m_running.store(false, std::memory_order_release);
                }
            });

            if (channelCount == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }

            handler.step();
        }
        PROXY_LOG_INFO("Loop stopped.");
    });
}

void SequentialStrategy::stop()
{
    m_running.store(false, std::memory_order_release);
    m_workerThread.request_stop();
}

void SequentialStrategy::wait()
{
    if (m_workerThread.joinable()) {
        m_workerThread.join();
    }
}

bool SequentialStrategy::isRunning() const noexcept
{
    return m_running.load(std::memory_order_acquire);
}

} // namespace Core::Threading
