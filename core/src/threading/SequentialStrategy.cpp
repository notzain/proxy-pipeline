#include "core/threading/SequentialStrategy.hpp"
#include "MessageDispatcher.hpp"
#include "backend/message/IngressFrame.hpp"
#include "common/compat/Span.hpp"
#include "core/handler/IHandler.hpp"
#include "log/Log.hpp"
#include <array>
#include <chrono>
#include <thread>

namespace Core::Threading {

SequentialStrategy::SequentialStrategy() = default;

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
    PROXY_LOG_INFO("Starting sequential loop", channelCount);

    m_workerThread = Common::Compat::jthread([this, &handler, channelCount, channelTimeout](Common::Compat::stop_token stoken) {
        std::array<::Backend::IngressFrame, 128> frames;
        std::size_t invalidEnvelopeCount = 0;

        while (!stoken.stop_requested() && m_running.load(std::memory_order_acquire)) {
            handler.forEachInputChannel([&](::Backend::IInputChannel& channel) {
                if (stoken.stop_requested() || !m_running.load(std::memory_order_acquire)) {
                    return;
                }
                if (channel.isIngressPaused()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    return;
                }

                auto result = channel.receiveBatch(frames, channelTimeout);

                // Even on partial error, process any messages already drained before handling the error.
                const std::size_t batchCount = result.isOk() ? result.unwrap() : result.unwrapErr().receivedCount;
                if (batchCount > 0) {
                    Detail::dispatchFrames(
                        handler,
                        channel.name(),
                        Common::Compat::span<const ::Backend::IngressFrame>(frames.data(), batchCount),
                        invalidEnvelopeCount,
                        nullptr);
                }

                if (result.isOk() || result.unwrapErr().cause.is<Common::Net::ReceiveTimeout>()) {
                    return;
                }
                if (result.unwrapErr().cause.is<Common::Net::ReceiveClosed>()) {
                    PROXY_LOG_ERROR("Input channel '{channel}' is closed", channel.name());
                } else {
                    PROXY_LOG_ERROR("Input channel '{channel}' failed: {errorMessage}",
                        channel.name(), result.unwrapErr().cause.message());
                }
                m_running.store(false, std::memory_order_release);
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
