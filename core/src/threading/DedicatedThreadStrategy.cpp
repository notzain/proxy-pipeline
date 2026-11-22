#include "core/threading/DedicatedThreadStrategy.hpp"
#include "MessageDispatcher.hpp"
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

            PROXY_LOG_DEBUG("Poller thread exited for channel '{channel}'", channelName);
        });
    });

    m_workerThreads.emplace_back([this, &handler](Common::Compat::stop_token stoken) {
        while (!stoken.stop_requested() && m_running.load(std::memory_order_acquire)) {
            if (m_serializeHandlerAccess) {
                std::lock_guard lock(m_handlerMutex);
                handler.step();
            } else {
                handler.step();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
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
