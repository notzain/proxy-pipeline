#include "core/threading/SequentialStrategy.hpp"
#include "MessageDispatcher.hpp"
#include "StepScheduler.hpp"
#include "backend/message/IngressFrame.hpp"
#include "common/compat/Span.hpp"
#include "core/handler/IHandler.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <exception>
#include <optional>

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
    m_fatalError.store(false, std::memory_order_release);
    m_running.store(true, std::memory_order_release);
    constexpr Handler::IHandler::Timeout channelTimeout { 50 };

    const auto channelCount = handler.inputChannelCount();
    const auto batchLimit = m_maxBatchSize;
    PROXY_LOG_INFO("Starting sequential loop", channelCount);

    m_workerThread = Common::Compat::jthread([this, &handler, channelCount, batchLimit, channelTimeout](Common::Compat::stop_token stoken) {
        try {
            std::array<::Backend::IngressFrame, DefaultMaxBatchSize> frames;
            std::size_t invalidEnvelopeCount = 0;
            std::optional<StepScheduler::Clock::time_point> nextStepDeadline = StepScheduler::Clock::now();

            while (!stoken.stop_requested() && m_running.load(std::memory_order_acquire)) {
                if (channelCount > 0) {
                    handler.forEachInputChannel([&](::Backend::IInputChannel& channel) {
                        if (stoken.stop_requested() || !m_running.load(std::memory_order_acquire)) {
                            return;
                        }

                        auto pollTimeout = channelTimeout;
                        if (nextStepDeadline.has_value()) {
                            const auto now = StepScheduler::Clock::now();
                            if (*nextStepDeadline <= now) {
                                pollTimeout = Handler::IHandler::Timeout { 0 };
                            } else {
                                const auto remaining = std::chrono::duration_cast<Handler::IHandler::Timeout>(*nextStepDeadline - now);
                                pollTimeout = std::min(channelTimeout, std::max(Handler::IHandler::Timeout { 1 }, remaining));
                            }
                        }

                        const auto outcome = Detail::pollChannelBatch(
                            channel,
                            Common::Compat::span<::Backend::IngressFrame>(frames.data(), batchLimit),
                            pollTimeout);

                        if (outcome.receivedCount > 0) {
                            Detail::dispatchFrames(
                                handler,
                                channel.name(),
                                Common::Compat::span<const ::Backend::IngressFrame>(frames.data(), outcome.receivedCount),
                                invalidEnvelopeCount,
                                nullptr);
                        }

                        if (!outcome.keepRunning) {
                            if (outcome.fatalError) {
                                m_fatalError.store(true, std::memory_order_release);
                            }
                            m_running.store(false, std::memory_order_release);
                        }
                    });

                    if (nextStepDeadline.has_value()
                        && !stoken.stop_requested()
                        && m_running.load(std::memory_order_acquire)
                        && StepScheduler::Clock::now() >= *nextStepDeadline) {
                        const auto stepStart = StepScheduler::Clock::now();
                        const auto action = handler.step();
                        const auto stepEnd = StepScheduler::Clock::now();
                        nextStepDeadline = StepScheduler::computeNextDeadline(action, stepStart, stepEnd);
                    }
                } else {
                    if (!nextStepDeadline.has_value()) {
                        StepScheduler::waitForStop(stoken, m_running);
                        break;
                    }
                    StepScheduler::waitUntil(*nextStepDeadline, stoken, m_running);
                    if (stoken.stop_requested() || !m_running.load(std::memory_order_acquire)) {
                        break;
                    }
                    const auto stepStart = StepScheduler::Clock::now();
                    const auto action = handler.step();
                    const auto stepEnd = StepScheduler::Clock::now();
                    nextStepDeadline = StepScheduler::computeNextDeadline(action, stepStart, stepEnd);
                }
            }
        } catch (const std::exception& e) {
            PROXY_LOG_CRITICAL("Unhandled exception in SequentialStrategy: {errorMessage}", e.what());
            m_fatalError.store(true, std::memory_order_release);
            m_running.store(false, std::memory_order_release);
        } catch (...) {
            PROXY_LOG_CRITICAL("Unhandled non-standard exception in SequentialStrategy");
            m_fatalError.store(true, std::memory_order_release);
            m_running.store(false, std::memory_order_release);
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

bool SequentialStrategy::hadFatalError() const noexcept
{
    return m_fatalError.load(std::memory_order_acquire);
}

} // namespace Core::Threading
