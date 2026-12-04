#include "core/threading/DedicatedThreadStrategy.hpp"
#include "MessageDispatcher.hpp"
#include "StepScheduler.hpp"
#include "backend/message/IngressFrame.hpp"
#include "common/compat/Span.hpp"
#include "core/handler/IHandler.hpp"
#include "log/Log.hpp"
#include <array>
#include <chrono>
#include <exception>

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
    m_stopSource = Common::Compat::stop_source { };
    const auto stopToken = m_stopSource.get_token();
    m_fatalError.store(false, std::memory_order_release);
    m_running.store(true, std::memory_order_release);
    constexpr Handler::IHandler::Timeout channelTimeout { 50 };

    const auto channelCount = handler.inputChannelCount();
    m_activeChannels.store(channelCount, std::memory_order_release);
    PROXY_LOG_INFO("Starting dedicated thread strategy", channelCount);

    handler.forEachInputChannel([this, &handler, channelTimeout, stopToken](::Backend::IInputChannel& channel) {
        auto* channelPtr = &channel;
        m_workerThreads.emplace_back([this, &handler, channelName = channel.name(), channelPtr, channelTimeout, stopToken](Common::Compat::stop_token threadStop) {
            PROXY_LOG_DEBUG("Poller thread started for channel '{channel}'", channelName);
            try {
                std::array<::Backend::IngressFrame, 128> frames;
                std::size_t invalidEnvelopeCount = 0;

                while (!threadStop.stop_requested() && !stopToken.stop_requested() && m_running.load(std::memory_order_acquire)) {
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
                        if (outcome.fatalError) {
                            m_fatalError.store(true, std::memory_order_release);
                        }
                        break;
                    }
                }
            } catch (const std::exception& e) {
                PROXY_LOG_CRITICAL("Unhandled exception in DedicatedThreadStrategy poller '{channel}': {errorMessage}",
                    channelName, e.what());
                m_fatalError.store(true, std::memory_order_release);
                m_running.store(false, std::memory_order_release);
                m_stopSource.request_stop();
            } catch (...) {
                PROXY_LOG_CRITICAL("Unhandled non-standard exception in DedicatedThreadStrategy poller '{channel}'",
                    channelName);
                m_fatalError.store(true, std::memory_order_release);
                m_running.store(false, std::memory_order_release);
                m_stopSource.request_stop();
            }

            if (m_activeChannels.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                m_running.store(false, std::memory_order_release);
                m_stopSource.request_stop();
            }

            PROXY_LOG_DEBUG("Poller thread exited for channel '{channel}'", channelName);
        });
    });

    m_workerThreads.emplace_back([this, &handler, stopToken](Common::Compat::stop_token) {
        try {
            StepScheduler::runLoop(
                handler,
                stopToken,
                m_running,
                m_serializeHandlerAccess ? &m_handlerMutex : nullptr);
        } catch (const std::exception& e) {
            PROXY_LOG_CRITICAL("Unhandled exception in DedicatedThreadStrategy step loop: {errorMessage}", e.what());
            m_fatalError.store(true, std::memory_order_release);
            m_running.store(false, std::memory_order_release);
            m_stopSource.request_stop();
        } catch (...) {
            PROXY_LOG_CRITICAL("Unhandled non-standard exception in DedicatedThreadStrategy step loop");
            m_fatalError.store(true, std::memory_order_release);
            m_running.store(false, std::memory_order_release);
            m_stopSource.request_stop();
        }
    });

    PROXY_LOG_INFO("Dedicated worker threads active", Proxy::Log::LogField("workerCount", m_workerThreads.size()));
}

void DedicatedThreadStrategy::stop()
{
    m_running.store(false, std::memory_order_release);
    m_stopSource.request_stop();
}

void DedicatedThreadStrategy::wait()
{
    for (auto& t : m_workerThreads) {
        if (t.joinable()) {
            t.join();
        }
    }
    m_workerThreads.clear();

    if (m_running.load(std::memory_order_acquire)) {
        StepScheduler::waitForStop(m_stopSource.get_token(), m_running);
    }
    m_running.store(false, std::memory_order_release);
}

bool DedicatedThreadStrategy::isRunning() const noexcept
{
    return m_running.load(std::memory_order_acquire);
}

bool DedicatedThreadStrategy::hadFatalError() const noexcept
{
    return m_fatalError.load(std::memory_order_acquire);
}

} // namespace Core::Threading
