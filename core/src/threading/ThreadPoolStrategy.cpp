#include "core/threading/ThreadPoolStrategy.hpp"
#include "MessageDispatcher.hpp"
#include "backend/IBackend.hpp"
#include "backend/message/MessageView.hpp"
#include "common/compat/Span.hpp"
#include "core/handler/IHandler.hpp"
#include "core/telemetry/MetricsRegistry.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <mutex>
#include <utility>

namespace Core::Threading {

namespace {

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

    using QueueType = Common::Queue::SpscQueue<::Backend::IngressFrame, 1024>;
    using SharedQueueType = Common::Queue::MpmcQueue<::Backend::IngressFrame, 4096>;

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
        bool singleInputChannel { true };
        Common::Compat::span<::Backend::IngressFrame> frames;
        Core::Telemetry::Counter& enqueueBlockingFallbackCounter;
        Core::Telemetry::Counter& ingressPauseCounter;
        Core::Telemetry::Counter& ingressResumeCounter;
        Handler::IHandler::Timeout timeout;
        Common::Compat::stop_token stoken;
    };

    /**
     * @brief Ingests zero-copy frames and enqueues them onto the shared MPMC work queue.
     */
    bool pollUnconstrained(
        const PollerContext& ctx,
        SharedQueueType& sharedQueue,
        Common::Net::FlowController* flowController)
    {
        if (flowController) {
            updateIngressFlowControl(
                ctx.channel,
                flowController->update(sharedQueue.size()),
                ctx.ingressPauseCounter,
                ctx.ingressResumeCounter);
        }

        const auto outcome = Detail::pollChannelBatch(ctx.channel, ctx.frames, ctx.timeout);
        const auto chIdx = static_cast<std::uint16_t>(ctx.channelIdx);
        for (std::size_t i = 0; i < outcome.receivedCount; ++i) {
            ctx.frames[i].setChannelIndex(chIdx);
            if (!sharedQueue.tryPush(std::move(ctx.frames[i]))) {
                ctx.enqueueBlockingFallbackCounter.increment();
                sharedQueue.push(std::move(ctx.frames[i]), ctx.stoken);
            }
        }
        return outcome.keepRunning;
    }

    /**
     * @brief Ingests zero-copy frames and groups them by client flow / channel to guarantee strict FIFO ordering.
     */
    bool pollStrictFifo(
        const PollerContext& ctx,
        Common::Compat::span<const std::unique_ptr<QueueType>> queues,
        Common::Compat::span<const std::unique_ptr<Common::Net::FlowController>> flowControllers)
    {
        bool anyThrottled = false;
        for (std::size_t i = 0; i < queues.size() && i < flowControllers.size(); ++i) {
            if (flowControllers[i] && flowControllers[i]->update(queues[i]->size())) {
                anyThrottled = true;
            }
        }
        updateIngressFlowControl(ctx.channel, anyThrottled, ctx.ingressPauseCounter, ctx.ingressResumeCounter);

        const auto outcome = Detail::pollChannelBatch(ctx.channel, ctx.frames, ctx.timeout);
        if (outcome.receivedCount == 0) {
            return outcome.keepRunning;
        }

        // Coalesce consecutive frames hashing to the same worker to amortize queue atomic/mutex overhead.
        const std::size_t numWorkers = queues.size();
        const auto chIdx = static_cast<std::uint16_t>(ctx.channelIdx);
        std::size_t runStart = 0;
        while (runStart < outcome.receivedCount) {
            const std::size_t workerIdx = computeFlowWorkerIndex(ctx.channelIdx, ctx.frames[runStart], numWorkers);
            const std::size_t runEnd = findContiguousFlowRun(
                runStart, outcome.receivedCount, ctx.channelIdx, ctx.frames, workerIdx, numWorkers);
            const std::size_t runCount = runEnd - runStart;

            auto populateFrames = [&](::Backend::IngressFrame& slot, std::size_t idx) {
                const std::size_t pktIdx = runStart + idx;
                ctx.frames[pktIdx].setChannelIndex(chIdx);
                slot = std::move(ctx.frames[pktIdx]);
            };

            // With 1 input channel, this poller is the sole producer for every worker SpscQueue (true 1P:1C),
            // bypassing the producer mutex. Multiple channels can hash to the same worker and must synchronize.
            if (ctx.singleInputChannel) {
                if (!queues[workerIdx]->tryPushBatchSingleProducer(runCount, populateFrames)) {
                    ctx.enqueueBlockingFallbackCounter.increment();
                    queues[workerIdx]->pushBatchSingleProducer(runCount, populateFrames, ctx.stoken);
                }
            } else {
                if (!queues[workerIdx]->tryPushBatch(runCount, populateFrames)) {
                    ctx.enqueueBlockingFallbackCounter.increment();
                    queues[workerIdx]->pushBatch(runCount, populateFrames, ctx.stoken);
                }
            }

            runStart = runEnd;
        }
        return outcome.keepRunning;
    }

    void runSharedQueueWorker(
        Handler::IHandler& handler,
        SharedQueueType& sharedQueue,
        Common::Compat::span<const std::string> channelNames,
        std::mutex* handlerMutex,
        Common::Compat::stop_token stoken)
    {
        std::size_t invalidEnvelopeCount = 0;
        std::uint32_t idleSpins = 0;

        auto drainOnce = [&]() -> std::size_t {
            std::array<::Backend::IngressFrame, 32> batchFrames;
            std::size_t loaded = 0;
            const std::size_t count = sharedQueue.popBatch(32, [&](::Backend::IngressFrame&& frame) {
                batchFrames[loaded++] = std::move(frame);
            });
            if (count > 0) {
                drainWorkerFrames(
                    handler,
                    channelNames,
                    Common::Compat::span<const ::Backend::IngressFrame>(batchFrames.data(), count),
                    invalidEnvelopeCount,
                    handlerMutex);
            }
            return count;
        };

        while (!stoken.stop_requested()) {
            if (drainOnce() > 0) {
                idleSpins = 0;
            } else if (++idleSpins < 64) {
                // Brief yield phase absorbs micro-bursts at low latency before sleeping to save CPU.
                std::this_thread::yield();
            } else {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        }
        while (drainOnce() > 0) { }
    }

    void runStrictFifoWorker(
        Handler::IHandler& handler,
        QueueType& workerQueue,
        Common::Compat::span<const std::string> channelNames,
        std::mutex* handlerMutex,
        Common::Compat::stop_token stoken)
    {
        std::size_t invalidEnvelopeCount = 0;
        auto dispatchSpan = [&](Common::Compat::span<const ::Backend::IngressFrame> frames) {
            drainWorkerFrames(handler, channelNames, frames, invalidEnvelopeCount, handlerMutex);
        };

        while (!stoken.stop_requested()) {
            // drainContiguous yields a direct span into the ring buffer, avoiding per-frame moves out of the queue.
            workerQueue.drainContiguous(64, dispatchSpan, stoken);
        }
        while (workerQueue.tryDrainContiguous(64, dispatchSpan) > 0) { }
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

void ThreadPoolStrategy::ensureWorkerQueues()
{
    if (!m_workerQueues.empty()) {
        return;
    }
    m_workerQueues.reserve(m_numWorkerThreads);
    m_workerFlowControllers.reserve(m_numWorkerThreads);
    for (std::size_t i = 0; i < m_numWorkerThreads; ++i) {
        m_workerQueues.emplace_back(std::make_unique<QueueType>());
        m_workerFlowControllers.emplace_back(std::make_unique<Common::Net::FlowController>(QueueType::BufferCapacity));
    }
}

void ThreadPoolStrategy::ensureSharedQueue()
{
    if (m_sharedQueue) {
        return;
    }
    m_sharedQueue = std::make_unique<SharedQueueType>();
    m_sharedFlowController = std::make_unique<Common::Net::FlowController>(SharedQueueType::BufferCapacity);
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

    if (m_strictFifo) {
        ensureWorkerQueues();
    } else {
        ensureSharedQueue();
    }
}

void ThreadPoolStrategy::setStrictFifo(bool enable) noexcept
{
    m_strictFifo = enable;
    if (enable) {
        ensureWorkerQueues();
    } else {
        ensureSharedQueue();
    }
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
    m_running.store(true, std::memory_order_release);
    constexpr Handler::IHandler::Timeout channelTimeout { 50 };

    m_channelNames.clear();
    handler.forEachInputChannel([this](::Backend::IInputChannel& channel) {
        m_channelNames.emplace_back(channel.name());
    });

    const auto channelCount = m_channelNames.size();
    auto& metrics = Core::Telemetry::MetricsRegistry::instance();
    auto* enqueueBlockingFallbackCounter = &metrics.counter(
        "queue_enqueue_blocking_fallbacks_total",
        "Queue enqueue attempts that required the blocking path because capacity was unavailable or a producer was contending");
    auto* ingressPauseCounter = &metrics.counter(
        "ingress_backpressure_pause_events_total",
        "Total number of times channel ingress was paused due to downstream queue saturation exceeding high watermark");
    auto* ingressResumeCounter = &metrics.counter(
        "ingress_backpressure_resume_events_total",
        "Total number of times channel ingress was resumed after downstream queues cleared below low watermark");
    PROXY_LOG_INFO("Starting thread pool", Proxy::Log::LogField("workerCount", m_numWorkerThreads), channelCount);

    if (m_strictFifo) {
        ensureWorkerQueues();
    } else {
        ensureSharedQueue();
    }

    // 1. Launch pool worker threads with partitioned queues
    for (std::size_t i = 0; i < m_numWorkerThreads; ++i) {
        m_workerThreads.emplace_back([this, &handler, i](Common::Compat::stop_token stoken) {
            const Common::Compat::span<const std::string> channelNamesSpan(m_channelNames.data(), m_channelNames.size());
            std::mutex* handlerMutex = m_serializeHandlerAccess ? &m_handlerMutex : nullptr;

            if (!m_strictFifo) {
                runSharedQueueWorker(handler, *m_sharedQueue, channelNamesSpan, handlerMutex, stoken);
                return;
            }
            runStrictFifoWorker(handler, *m_workerQueues[i], channelNamesSpan, handlerMutex, stoken);
        });
    }

    // 2. Launch channel poller threads to enqueue message frames
    const bool enforceFifo = m_strictFifo;
    const bool singleInputChannel = (channelCount <= 1);
    std::size_t channelIdx = 0;
    handler.forEachInputChannel([this, channelTimeout, enforceFifo, singleInputChannel, &channelIdx, enqueueBlockingFallbackCounter, ingressPauseCounter, ingressResumeCounter](::Backend::IInputChannel& channel) {
        auto* channelPtr = &channel;
        const auto currentChannelIdx = channelIdx++;
        m_channelThreads.emplace_back([this, channelName = channel.name(), channelPtr, currentChannelIdx, singleInputChannel, channelTimeout, enforceFifo, enqueueBlockingFallbackCounter, ingressPauseCounter, ingressResumeCounter](Common::Compat::stop_token stoken) {
            std::array<::Backend::IngressFrame, 64> batchFrames;

            while (!stoken.stop_requested() && m_running.load(std::memory_order_acquire)) {
                PollerContext ctx {
                    channelName,
                    *channelPtr,
                    currentChannelIdx,
                    singleInputChannel,
                    Common::Compat::span<::Backend::IngressFrame>(batchFrames.data(), batchFrames.size()),
                    *enqueueBlockingFallbackCounter,
                    *ingressPauseCounter,
                    *ingressResumeCounter,
                    channelTimeout,
                    stoken
                };

                if (!enforceFifo) {
                    if (!pollUnconstrained(ctx, *m_sharedQueue, m_sharedFlowController.get())) {
                        break;
                    }
                } else {
                    if (!pollStrictFifo(ctx, m_workerQueues, m_workerFlowControllers)) {
                        break;
                    }
                }
            }
        });
    });

    // 3. Launch background periodic step() thread
    m_stepThread = Common::Compat::jthread([this, &handler](Common::Compat::stop_token stoken) {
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

    PROXY_LOG_INFO("Thread pool active.");
}

void ThreadPoolStrategy::stop()
{
    m_running.store(false, std::memory_order_release);

    for (auto& t : m_channelThreads) {
        t.request_stop();
    }
    m_stepThread.request_stop();

    for (auto& t : m_workerThreads) {
        t.request_stop();
    }

    if (m_sharedQueue) {
        m_sharedQueue->stop();
    }
    for (const auto& wq : m_workerQueues) {
        wq->stop();
    }
}

void ThreadPoolStrategy::wait()
{
    joinThreads(m_channelThreads);

    if (m_stepThread.joinable()) {
        m_stepThread.join();
    }

    joinThreads(m_workerThreads);
}

bool ThreadPoolStrategy::isRunning() const noexcept
{
    return m_running.load(std::memory_order_acquire);
}

} // namespace Core::Threading
