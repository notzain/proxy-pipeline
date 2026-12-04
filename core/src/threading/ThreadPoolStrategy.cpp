#include "core/threading/ThreadPoolStrategy.hpp"
#include "MessageDispatcher.hpp"
#include "StepScheduler.hpp"
#include "backend/IBackend.hpp"
#include "backend/message/MessageView.hpp"
#include "common/compat/CpuPause.hpp"
#include "common/compat/Span.hpp"
#include "core/handler/IHandler.hpp"
#include "core/telemetry/MetricsRegistry.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <exception>
#include <iterator>
#include <mutex>
#include <optional>
#include <utility>

namespace Core::Threading {

namespace {

    using FrameQueue = Common::Queue::BlockingConcurrentQueue<::Backend::IngressFrame>;

    std::size_t computeFlowWorkerIndex(
        std::size_t channelIdx,
        const ::Backend::IngressFrame& frame,
        std::size_t numWorkers) noexcept
    {
        if (frame.format() == ::Backend::PayloadFormat::Enveloped) {
            if (const auto optView = frame.resolveMessageView()) {
                if (numWorkers <= 1) {
                    return 0;
                }
                const auto meta = optView->metadata();
                if (!meta.empty()) {
                    // FNV-1a mix of channel index + protocol + opaque metadata bytes to pin flow to a consistent worker
                    std::uint64_t hash = 14695981039346656037ULL ^ channelIdx;
                    hash = (hash ^ optView->protocol().value()) * 1099511628211ULL;
                    for (const std::byte b : meta) {
                        hash = (hash ^ static_cast<std::uint8_t>(b)) * 1099511628211ULL;
                    }
                    return static_cast<std::size_t>(hash % numWorkers);
                }
            }
        }
        if (numWorkers <= 1) {
            return 0;
        }
        return channelIdx % numWorkers;
    }

    /**
     * @brief Drains frames from a worker queue, grouping by channel for batched handler invocation.
     */
    void drainWorkerFrames(
        Handler::IHandler& handler,
        Common::Compat::span<const std::string> channelNames,
        Common::Compat::span<const ::Backend::IngressFrame> frames,
        std::size_t& invalidEnvelopeCount,
        std::mutex* handlerMutex)
    {
        const std::size_t drainCount = frames.size();
        std::size_t batchStart = 0;

        // Group consecutive frames from the same input channel so IHandler::processBatch() runs vectorized.
        while (batchStart < drainCount) {
            const std::uint16_t chIdx = frames[batchStart].channelIndex();
            std::size_t batchEnd = batchStart + 1;
            while (batchEnd < drainCount && frames[batchEnd].channelIndex() == chIdx) {
                ++batchEnd;
            }
            const std::string_view chName = (chIdx < channelNames.size())
                ? std::string_view(channelNames[chIdx])
                : std::string_view { };
            Detail::dispatchFrames(
                handler,
                chName,
                frames.subspan(batchStart, batchEnd - batchStart),
                invalidEnvelopeCount,
                handlerMutex);
            batchStart = batchEnd;
        }
    }

    /**
     * @brief Identifies contiguous run of frames that hash to the same worker index.
     */
    std::size_t findContiguousFlowRun(
        std::size_t startIndex,
        std::size_t totalReceived,
        std::size_t channelIdx,
        Common::Compat::span<const ::Backend::IngressFrame> frames,
        std::size_t expectedWorkerIdx,
        std::size_t numWorkers) noexcept
    {
        std::size_t runEnd = startIndex + 1;
        while (runEnd < totalReceived) {
            if (computeFlowWorkerIndex(channelIdx, frames[runEnd], numWorkers) != expectedWorkerIdx) {
                break;
            }
            ++runEnd;
        }
        return runEnd;
    }

    void updateIngressFlowControl(
        ::Backend::IInputChannel& channel,
        bool throttled,
        Core::Telemetry::Counter& pauseCounter,
        Core::Telemetry::Counter& resumeCounter)
    {
        if (throttled) {
            if (!channel.isIngressPaused()) {
                channel.pauseIngress();
                pauseCounter.increment();
            }
            return;
        }
        if (channel.isIngressPaused()) {
            channel.resumeIngress();
            resumeCounter.increment();
        }
    }

    struct PollerContext {
        std::string_view channelName;
        ::Backend::IInputChannel& channel;
        std::size_t channelIdx { 0 };
        Common::Compat::span<::Backend::IngressFrame> frames;
        Core::Telemetry::Counter& enqueueBlockingFallbackCounter;
        Core::Telemetry::Counter& ingressPauseCounter;
        Core::Telemetry::Counter& ingressResumeCounter;
        Handler::IHandler::Timeout timeout;
        Common::Compat::stop_token stoken;
    };

    /**
     * @brief Bulk-enqueues a contiguous span of frames into a pre-allocated moodycamel queue
     *        without heap allocation, applying cooperative backpressure if soft capacity is full.
     */
    void enqueueFrameSpan(
        FrameQueue& queue,
        Common::Queue::ProducerToken& producerToken,
        std::size_t softCapacity,
        Common::Compat::span<::Backend::IngressFrame> frames,
        Core::Telemetry::Counter& fallbackCounter,
        const Common::Compat::stop_token& stoken)
    {
        if (frames.empty()) {
            return;
        }
        if (queue.size_approx() < softCapacity
            && queue.try_enqueue_bulk(producerToken, std::make_move_iterator(frames.begin()), frames.size())) {
            return;
        }

        fallbackCounter.increment();
        Common::Compat::SpinBackoff backoff(0, 64, std::chrono::microseconds(50));
        while (!stoken.stop_requested()) {
            if (queue.size_approx() < softCapacity
                && queue.try_enqueue_bulk(producerToken, std::make_move_iterator(frames.begin()), frames.size())) {
                return;
            }
            backoff.waitOnce();
        }
    }

    /**
     * @brief Ingests zero-copy frames and enqueues them onto the shared MPMC work queue.
     */
    bool pollUnconstrained(
        const PollerContext& ctx,
        FrameQueue& sharedQueue,
        Common::Queue::ProducerToken& producerToken,
        Common::Net::FlowController* flowController,
        bool& fatalError)
    {
        if (flowController) {
            updateIngressFlowControl(
                ctx.channel,
                flowController->update(sharedQueue.size_approx()),
                ctx.ingressPauseCounter,
                ctx.ingressResumeCounter);
        }

        const auto outcome = Detail::pollChannelBatch(ctx.channel, ctx.frames, ctx.timeout);
        if (outcome.fatalError) {
            fatalError = true;
        }
        if (outcome.receivedCount == 0) {
            return outcome.keepRunning;
        }
        const auto chIdx = static_cast<std::uint16_t>(ctx.channelIdx);
        for (std::size_t i = 0; i < outcome.receivedCount; ++i) {
            ctx.frames[i].setChannelIndex(chIdx);
        }
        enqueueFrameSpan(
            sharedQueue,
            producerToken,
            ThreadPoolStrategy::SharedQueueCapacity,
            ctx.frames.first(outcome.receivedCount),
            ctx.enqueueBlockingFallbackCounter,
            ctx.stoken);
        return outcome.keepRunning;
    }

    /**
     * @brief Ingests zero-copy frames and groups them by client flow / channel to guarantee strict FIFO ordering.
     */
    bool pollStrictFifo(
        const PollerContext& ctx,
        Common::Compat::span<const std::unique_ptr<FrameQueue>> queues,
        Common::Compat::span<Common::Queue::ProducerToken> producerTokens,
        Common::Compat::span<const std::unique_ptr<Common::Net::FlowController>> flowControllers,
        bool& fatalError)
    {
        bool anyThrottled = false;
        for (std::size_t i = 0; i < queues.size() && i < flowControllers.size(); ++i) {
            if (flowControllers[i] && flowControllers[i]->update(queues[i]->size_approx())) {
                anyThrottled = true;
            }
        }
        updateIngressFlowControl(ctx.channel, anyThrottled, ctx.ingressPauseCounter, ctx.ingressResumeCounter);

        const auto outcome = Detail::pollChannelBatch(ctx.channel, ctx.frames, ctx.timeout);
        if (outcome.fatalError) {
            fatalError = true;
        }
        if (outcome.receivedCount == 0) {
            return outcome.keepRunning;
        }

        // Coalesce consecutive frames hashing to the same worker to amortize queue atomic overhead.
        const std::size_t numWorkers = queues.size();
        const auto chIdx = static_cast<std::uint16_t>(ctx.channelIdx);
        std::size_t runStart = 0;
        while (runStart < outcome.receivedCount) {
            const std::size_t workerIdx = computeFlowWorkerIndex(ctx.channelIdx, ctx.frames[runStart], numWorkers);
            const std::size_t runEnd = findContiguousFlowRun(
                runStart, outcome.receivedCount, ctx.channelIdx, ctx.frames, workerIdx, numWorkers);
            const std::size_t runCount = runEnd - runStart;

            for (std::size_t i = runStart; i < runEnd; ++i) {
                ctx.frames[i].setChannelIndex(chIdx);
            }
            enqueueFrameSpan(
                *queues[workerIdx],
                producerTokens[workerIdx],
                ThreadPoolStrategy::WorkerQueueCapacity,
                ctx.frames.subspan(runStart, runCount),
                ctx.enqueueBlockingFallbackCounter,
                ctx.stoken);

            runStart = runEnd;
        }
        return outcome.keepRunning;
    }

    /**
     * @brief Unified worker loop with a persistent thread-local `ConsumerToken` and reusable
     *        64-frame stack buffer (zero per-drain buffer construction/destruction).
     */
    void runWorkerLoop(
        Handler::IHandler& handler,
        FrameQueue& queue,
        Common::Compat::span<const std::string> channelNames,
        std::mutex* handlerMutex,
        Common::Compat::stop_token stoken)
    {
        std::size_t invalidEnvelopeCount = 0;
        Common::Queue::ConsumerToken consumerToken(queue);
        std::array<::Backend::IngressFrame, 64> batchFrames;

        auto dispatchPopped = [&](std::size_t popped) {
            drainWorkerFrames(
                handler,
                channelNames,
                Common::Compat::span<const ::Backend::IngressFrame>(batchFrames.data(), popped),
                invalidEnvelopeCount,
                handlerMutex);
            // Release BufferPool / SHM / MappedFile leases immediately after batch processing.
            for (std::size_t i = 0; i < popped; ++i) {
                batchFrames[i].reset();
            }
        };

        while (!stoken.stop_requested()) {
            std::size_t popped = queue.try_dequeue_bulk(consumerToken, batchFrames.data(), batchFrames.size());
            if (popped == 0) {
                popped = queue.wait_dequeue_bulk_timed(
                    consumerToken, batchFrames.data(), batchFrames.size(), std::chrono::milliseconds(1));
            }
            if (popped > 0) {
                dispatchPopped(popped);
            }
        }

        while (true) {
            const std::size_t popped = queue.try_dequeue_bulk(consumerToken, batchFrames.data(), batchFrames.size());
            if (popped == 0) {
                break;
            }
            dispatchPopped(popped);
        }
    }

    void joinThreads(std::vector<Common::Compat::jthread>& threads)
    {
        for (auto& t : threads) {
            if (t.joinable()) {
                t.join();
            }
        }
        threads.clear();
    }

} // namespace

void ThreadPoolStrategy::prepareWorkerQueues(std::size_t explicitProducers)
{
    m_workerQueues.clear();
    m_workerQueues.reserve(m_numWorkerThreads);
    for (std::size_t i = 0; i < m_numWorkerThreads; ++i) {
        m_workerQueues.emplace_back(std::make_unique<FrameQueue>(WorkerQueueCapacity, explicitProducers, 0));
    }
}

void ThreadPoolStrategy::prepareSharedQueue(std::size_t explicitProducers)
{
    m_sharedQueue = std::make_unique<FrameQueue>(SharedQueueCapacity, explicitProducers, 0);
}

ThreadPoolStrategy::ThreadPoolStrategy(
    std::size_t numWorkerThreads,
    bool strictFifo,
    bool serializeHandlerAccess)
    : m_numWorkerThreads(numWorkerThreads)
    , m_strictFifo(strictFifo)
    , m_serializeHandlerAccess(serializeHandlerAccess)
{
    if (m_numWorkerThreads == 0) {
        m_numWorkerThreads = std::max(2UL, static_cast<std::size_t>(std::thread::hardware_concurrency()));
    }
}

void ThreadPoolStrategy::setStrictFifo(bool enable) noexcept
{
    m_strictFifo = enable;
}

bool ThreadPoolStrategy::isStrictFifo() const noexcept
{
    return m_strictFifo;
}

ThreadPoolStrategy::~ThreadPoolStrategy()
{
    stop();
    wait();
}

void ThreadPoolStrategy::start(Handler::IHandler& handler)
{
    m_fatalError.store(false, std::memory_order_release);
    m_running.store(true, std::memory_order_release);
    constexpr Handler::IHandler::Timeout channelTimeout { 50 };

    m_channelNames.clear();
    handler.forEachInputChannel([this](::Backend::IInputChannel& channel) {
        m_channelNames.emplace_back(channel.name());
    });

    const auto channelCount = m_channelNames.size();
    const std::size_t explicitProducers = std::max<std::size_t>(1, channelCount);

    auto& metrics = Core::Telemetry::MetricsRegistry::instance();
    auto* enqueueBlockingFallbackCounter = &metrics.enqueueBlockingFallbacksCounter();
    auto* ingressPauseCounter = &metrics.ingressPauseEventsCounter();
    auto* ingressResumeCounter = &metrics.ingressResumeEventsCounter();
    PROXY_LOG_INFO("Starting thread pool", Proxy::Log::LogField("workerCount", m_numWorkerThreads), channelCount);

    if (m_strictFifo) {
        prepareWorkerQueues(explicitProducers);
    } else {
        prepareSharedQueue(explicitProducers);
    }

    // 1. Launch pool worker threads
    for (std::size_t i = 0; i < m_numWorkerThreads; ++i) {
        m_workerThreads.emplace_back([this, &handler, i](Common::Compat::stop_token stopToken) {
            try {
                const Common::Compat::span<const std::string> channelNamesSpan(m_channelNames.data(), m_channelNames.size());
                std::mutex* handlerMutex = m_serializeHandlerAccess ? &m_handlerMutex : nullptr;
                FrameQueue& targetQueue = m_strictFifo ? *m_workerQueues[i] : *m_sharedQueue;
                runWorkerLoop(handler, targetQueue, channelNamesSpan, handlerMutex, stopToken);
            } catch (const std::exception& e) {
                PROXY_LOG_CRITICAL("Unhandled exception in ThreadPoolStrategy worker {workerIndex}: {errorMessage}", i, e.what());
                m_fatalError.store(true, std::memory_order_release);
                stop();
            } catch (...) {
                PROXY_LOG_CRITICAL("Unhandled non-standard exception in ThreadPoolStrategy worker {workerIndex}", i);
                m_fatalError.store(true, std::memory_order_release);
                stop();
            }
        });
    }

    // 2. Launch channel poller threads with explicit per-queue ProducerTokens
    m_activeChannels.store(channelCount, std::memory_order_release);
    const bool enforceFifo = m_strictFifo;
    std::size_t channelIdx = 0;
    handler.forEachInputChannel([this, channelTimeout, enforceFifo, &channelIdx, enqueueBlockingFallbackCounter, ingressPauseCounter, ingressResumeCounter](::Backend::IInputChannel& channel) {
        auto* channelPtr = &channel;
        const auto currentChannelIdx = channelIdx++;
        m_channelThreads.emplace_back([this, channelName = channel.name(), channelPtr, currentChannelIdx, channelTimeout, enforceFifo, enqueueBlockingFallbackCounter, ingressPauseCounter, ingressResumeCounter](Common::Compat::stop_token stopToken) {
            try {
                std::array<::Backend::IngressFrame, 64> batchFrames;
                PollerContext ctx {
                    channelName,
                    *channelPtr,
                    currentChannelIdx,
                    Common::Compat::span<::Backend::IngressFrame>(batchFrames.data(), batchFrames.size()),
                    *enqueueBlockingFallbackCounter,
                    *ingressPauseCounter,
                    *ingressResumeCounter,
                    channelTimeout,
                    stopToken
                };

                std::optional<Common::Queue::ProducerToken> sharedProducerToken;
                std::vector<Common::Queue::ProducerToken> workerProducerTokens;
                std::vector<std::unique_ptr<Common::Net::FlowController>> localWorkerFlowControllers;
                std::unique_ptr<Common::Net::FlowController> localSharedFlowController;
                if (enforceFifo) {
                    workerProducerTokens.reserve(m_workerQueues.size());
                    localWorkerFlowControllers.reserve(m_workerQueues.size());
                    for (const auto& wq : m_workerQueues) {
                        workerProducerTokens.emplace_back(*wq);
                        localWorkerFlowControllers.emplace_back(std::make_unique<Common::Net::FlowController>(WorkerQueueCapacity));
                    }
                } else {
                    sharedProducerToken.emplace(*m_sharedQueue);
                    localSharedFlowController = std::make_unique<Common::Net::FlowController>(SharedQueueCapacity);
                }

                while (!stopToken.stop_requested() && m_running.load(std::memory_order_acquire)) {
                    bool fatalError = false;
                    const bool ok = enforceFifo
                        ? pollStrictFifo(ctx, m_workerQueues, workerProducerTokens, localWorkerFlowControllers, fatalError)
                        : pollUnconstrained(ctx, *m_sharedQueue, *sharedProducerToken, localSharedFlowController.get(), fatalError);
                    if (fatalError) {
                        m_fatalError.store(true, std::memory_order_release);
                    }
                    if (!ok) {
                        break;
                    }
                }
            } catch (const std::exception& e) {
                PROXY_LOG_CRITICAL("Unhandled exception in ThreadPoolStrategy poller '{channel}': {errorMessage}",
                    channelName, e.what());
                m_fatalError.store(true, std::memory_order_release);
                stop();
            } catch (...) {
                PROXY_LOG_CRITICAL("Unhandled non-standard exception in ThreadPoolStrategy poller '{channel}'",
                    channelName);
                m_fatalError.store(true, std::memory_order_release);
                stop();
            }

            if (m_activeChannels.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                m_running.store(false, std::memory_order_release);
                m_stepThread.request_stop();
            }
        });
    });

    // 3. Launch background periodic step() thread
    m_stepThread = Common::Compat::jthread([this, &handler](Common::Compat::stop_token stopToken) {
        try {
            StepScheduler::runLoop(
                handler,
                stopToken,
                m_running,
                m_serializeHandlerAccess ? &m_handlerMutex : nullptr);
        } catch (const std::exception& e) {
            PROXY_LOG_CRITICAL("Unhandled exception in ThreadPoolStrategy step loop: {errorMessage}", e.what());
            m_fatalError.store(true, std::memory_order_release);
            stop();
        } catch (...) {
            PROXY_LOG_CRITICAL("Unhandled non-standard exception in ThreadPoolStrategy step loop");
            m_fatalError.store(true, std::memory_order_release);
            stop();
        }
    });

    PROXY_LOG_INFO("Thread pool active.");
}

void ThreadPoolStrategy::stop()
{
    m_running.store(false, std::memory_order_release);

    for (auto& t : m_channelThreads) {
        t.request_stop();
    }
    m_stepThread.request_stop();
}

void ThreadPoolStrategy::wait()
{
    // Join all ingress pollers first so no new frames can be enqueued after
    // worker threads receive their stop signal and run their final drain loop.
    joinThreads(m_channelThreads);

    if (m_stepThread.joinable()) {
        m_stepThread.join();
    }

    for (auto& t : m_workerThreads) {
        t.request_stop();
    }
    joinThreads(m_workerThreads);
}

bool ThreadPoolStrategy::isRunning() const noexcept
{
    return m_running.load(std::memory_order_acquire);
}

bool ThreadPoolStrategy::hadFatalError() const noexcept
{
    return m_fatalError.load(std::memory_order_acquire);
}

} // namespace Core::Threading
