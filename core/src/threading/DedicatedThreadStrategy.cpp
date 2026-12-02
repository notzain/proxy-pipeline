#include "core/threading/DedicatedThreadStrategy.hpp"
#include "MessageDispatcher.hpp"
#include "StepScheduler.hpp"
#include "backend/message/IngressFrame.hpp"
#include "common/compat/Span.hpp"
#include "core/handler/IHandler.hpp"
#include "log/Log.hpp"
#include <array>
#include <chrono>

namespace Core::Threading {

DedicatedThreadStrategy::DedicatedThreadStrategy(bool serializeHandlerAccess)
    : m_serializeHandlerAccess(serializeHandlerAccess)
{
}

DedicatedThreadStrategy::~DedicatedThreadStrategy()
{
    stop();
    wait();
}

void DedicatedThreadStrategy::start(Handler::IHandler& handler)
{
    m_running.store(true, std::memory_order_release);
    constexpr Handler::IHandler::Timeout channelTimeout { 50 };

    const auto channelCount = handler.inputChannelCount();
    m_activeChannels.store(channelCount, std::memory_order_release);
    PROXY_LOG_INFO("Starting dedicated thread strategy", channelCount);

    handler.forEachInputChannel([this, &handler, channelTimeout](::Backend::IInputChannel& channel) {
        auto* channelPtr = &channel;
        m_workerThreads.emplace_back([this, &handler, channelName = channel.name(), channelPtr, channelTimeout](Common::Compat::stop_token stoken) {
            PROXY_LOG_DEBUG("Poller thread started for channel '{channel}'", channelName);

            std::array<::Backend::IngressFrame, 128> frames;
            std::size_t invalidEnvelopeCount = 0;

            while (!stoken.stop_requested() && m_running.load(std::memory_order_acquire)) {
                const auto outcome = Detail::pollChannelBatch(*channelPtr, frames, channelTimeout);
                if (outcome.receivedCount > 0) {
                    Detail::dispatchFrames(
                        handler,
                        channelName,
                        Common::Compat::span<const ::Backend::IngressFrame>(frames.data(), outcome.receivedCount),
                        invalidEnvelopeCount,
                        m_serializeHandlerAccess ? &m_handlerMutex : nullptr);
                }
                if (!outcome.keepRunning) {
                    break;
                }
            }

            if (m_activeChannels.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                m_running.store(false, std::memory_order_release);
            }

            PROXY_LOG_DEBUG("Poller thread exited for channel '{channel}'", channelName);
        });
    });

    m_workerThreads.emplace_back([this, &handler](Common::Compat::stop_token stoken) {
        StepScheduler::runLoop(
            handler,
            stoken,
            m_running,
            m_serializeHandlerAccess ? &m_handlerMutex : nullptr);
    });

    PROXY_LOG_INFO("Dedicated worker threads active", Proxy::Log::LogField("workerCount", m_workerThreads.size()));
}

void DedicatedThreadStrategy::stop()
{
    m_running.store(false, std::memory_order_release);
    for (auto& t : m_workerThreads) {
        t.request_stop();
    }
}

void DedicatedThreadStrategy::wait()
{
    for (auto& t : m_workerThreads) {
        if (t.joinable()) {
            t.join();
        }
    }
    m_workerThreads.clear();
}

bool DedicatedThreadStrategy::isRunning() const noexcept
{
    return m_running.load(std::memory_order_acquire);
}

} // namespace Core::Threading
