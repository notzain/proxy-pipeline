#include "core/threading/ThreadPoolStrategy.hpp"
#include "IngressBatchScratch.hpp"
#include "MessageDispatcher.hpp"
#include "backend/IBackend.hpp"
#include "backend/message/MessageView.hpp"
#include "common/compat/Span.hpp"
#include "common/memory/ByteView.hpp"
#include "common/memory/ParallelArray.hpp"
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
        Common::Compat::span<const std::byte> rawPacket,
        ::Backend::PayloadFormat format,
        std::size_t numWorkers,
        std::optional<::Backend::MessageView>* outParsedView = nullptr) noexcept
    {
        if (outParsedView) {
            outParsedView->reset();
        }
        if (format == ::Backend::PayloadFormat::Enveloped) {
            if (const auto optView = Backend::MessageView::from(rawPacket)) {
                if (outParsedView) {
                    *outParsedView = *optView;
                }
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
     * @brief Drains tasks from an SPSC worker queue, grouping by channel for batched handler invocation.
     */
    void drainWorkerTasks(
        Handler::IHandler& handler,
        Common::Compat::span<const MessageTask> tasks,
        std::size_t& invalidEnvelopeCount,
        std::mutex* handlerMutex)
    {
        const std::size_t drainCount = tasks.size();
        std::size_t batchStart = 0;
        Common::Memory::ParallelArray<16, Common::Compat::span<const std::byte>, ::Backend::PayloadFormat, ::Backend::Lease, std::optional<::Backend::MessageView>> batch;

        // Group consecutive tasks from the same input channel so IHandler::processBatch() runs vectorized.
        while (batchStart < drainCount) {
            std::string_view chName = tasks[batchStart].channelName();
            std::size_t batchEnd = batchStart + 1;
            while (batchEnd < drainCount && tasks[batchEnd].channelName() == chName) {
                ++batchEnd;
            }
            std::size_t spanCount = batchEnd - batchStart;
            batch.clear();
            for (std::size_t k = 0; k < spanCount; ++k) {
                const auto& task = tasks[batchStart + k];
                batch.push_back(
                    Common::Memory::ByteView(task.payload()),
                    task.format(),
                    std::move(task.lease()),
                    task.parsedView());
            }
            Detail::dispatchReceivedBatch(
                handler,
                chName,
                batch.span<0>(),
                batch.span<1>(),
                batch.span<2>(),
                invalidEnvelopeCount,
                handlerMutex,
                batch.span<3>());
            batchStart = batchEnd;
        }
    }

    using QueueType = Common::Queue::SpscQueue<MessageTask, 1024>;
    using SharedQueueType = Common::Queue::MpmcQueue<MessageTask, 4096>;

    /**
     * @brief Populates a MessageTask from a BufferSlot and optional pre-acquired BufferSlice.
     */
    void populateTaskFromSlot(
        MessageTask& task,
        std::string_view channelName,
        ::Backend::BufferSlot& slot,
        std::optional<Common::Memory::BufferSlice>& preSlice,
        const std::optional<::Backend::MessageView>& preParsed = std::nullopt)
    {
        if (slot.isLeased()) {
            // Zero-copy external view (e.g. Vendor / SHM): transfer view + lease + format without touching buffers.
            task.assignLeased(channelName, slot.filledSpan(), std::move(slot.lease), slot.format());
            if (preParsed.has_value()) {
                task.setParsedEnvelope(*preParsed);
            }
            return;
        }

        task.setLease(std::move(slot.lease));
        const std::size_t pktSize = slot.size;
        if (preSlice.has_value()) {
            // Keep > SmallBufferSize payloads in their BufferSlice (0 copies); copy <= SmallBufferSize
            // into the inline SBO slot so the 64 KB pool block is returned to the pool immediately.
            if (pktSize > MessageTask::SmallBufferSize) {
                task.assignSlice(channelName, std::move(*preSlice), pktSize);
            } else {
                task.assign(channelName, preSlice->span().subspan(0, pktSize));
            }
            preSlice.reset();
        } else {
            // Pool was exhausted: copy from fallback scratch buffer.
            task.assign(channelName, slot.filledSpan());
        }

        if (preParsed.has_value()) {
            task.setParsedEnvelope(*preParsed);
        }
    }

    /**
     * @brief Identifies contiguous run of slots that hash to the same worker index.
     */
    std::size_t findContiguousFlowRun(
        std::size_t startIndex,
        std::size_t totalReceived,
        std::size_t channelIdx,
        Common::Compat::span<const ::Backend::BufferSlot> slots,
        std::size_t expectedWorkerIdx,
        std::size_t numWorkers,
        Common::Compat::span<std::optional<::Backend::MessageView>> parsedViews) noexcept
    {
        std::size_t runEnd = startIndex + 1;
        while (runEnd < totalReceived) {
            Common::Memory::ByteView nextSpan(slots[runEnd].filledSpan());
            std::optional<::Backend::MessageView> nextParsed;
            if (computeFlowWorkerIndex(channelIdx, nextSpan, slots[runEnd].format(), numWorkers, &nextParsed) != expectedWorkerIdx) {
                break;
            }
            if (runEnd < parsedViews.size()) {
                parsedViews[runEnd] = nextParsed;
            }
            ++runEnd;
        }
        return runEnd;
    }

    bool channelFailed(std::string_view channelName, const Common::Net::ReceiveError& error)
    {
        if (error.is<Common::Net::ReceiveTimeout>()) {
            return false;
        }
        if (error.is<Common::Net::ReceiveClosed>()) {
            PROXY_LOG_ERROR("Input channel '{channel}' is closed", channelName);
            return true;
        }
        {
            PROXY_LOG_ERROR("Input channel '{channel}' failed: {errorMessage}",
                channelName, error.message());
            return true;
        }
    }

    bool channelFailed(std::string_view channelName, const Common::Net::BatchResult& result)
    {
        return !result.isOk() && channelFailed(channelName, result.unwrapErr().cause);
    }

    /**
     * @brief Context bundle grouping all invariant dependencies required by channel poller loops.
     */
    struct PollerContext {
        std::string_view channelName;
        ::Backend::IInputChannel& channel;
        std::size_t channelIdx { 0 };
        bool singleInputChannel { true };
        const std::shared_ptr<Common::Memory::BufferPool>& bufferPool;
        Detail::IngressBatchScratch<16>& scratch;
        Core::Telemetry::Counter& enqueueBlockingFallbackCounter;
        Core::Telemetry::Counter& ingressPauseCounter;
        Core::Telemetry::Counter& ingressResumeCounter;
        Handler::IHandler::Timeout timeout;
        Common::Compat::stop_token stoken;
    };

    /**
     * @brief Ingests datagrams into pooled BufferSlices or leased views and enqueues them onto the shared MPMC work queue.
     */
    bool pollUnconstrained(
        const PollerContext& ctx,
        SharedQueueType& sharedQueue,
        Common::Net::FlowController* flowController)
    {
        // Dynamic Ingress Flow Control via FlowController
        if (flowController) {
            if (flowController->update(sharedQueue.size())) {
                if (!ctx.channel.isIngressPaused()) {
                    ctx.channel.pauseIngress();
                    ctx.ingressPauseCounter.increment();
                }
            } else if (ctx.channel.isIngressPaused()) {
                ctx.channel.resumeIngress();
                ctx.ingressResumeCounter.increment();
            }
        }
        if (ctx.channel.isIngressPaused()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return true;
        }

        auto batchSlots = ctx.scratch.preparePooled(ctx.channel, ctx.bufferPool);

        auto result = ctx.channel.receiveBatch(batchSlots, ctx.timeout);
        const bool failed = channelFailed(ctx.channelName, result);
        const std::size_t received = result.isOk() ? result.unwrap() : result.unwrapErr().receivedCount;
        ctx.scratch.releaseUnusedFrom(received);
        if (failed && received == 0) {
            return false;
        }

        for (std::size_t i = 0; i < received; ++i) {
            MessageTask task;
            populateTaskFromSlot(task, ctx.channelName, batchSlots[i], ctx.scratch.slice(i));
            if (!sharedQueue.tryPush(std::move(task))) {
                ctx.enqueueBlockingFallbackCounter.increment();
                sharedQueue.push(std::move(task), ctx.stoken);
            }
        }
        return !failed;
    }

    /**
     * @brief Ingests datagrams and groups them by client flow / channel to guarantee strict FIFO ordering.
     */
    bool pollStrictFifo(
        const PollerContext& ctx,
        Common::Compat::span<const std::unique_ptr<QueueType>> queues,
        Common::Compat::span<const std::unique_ptr<Common::Net::FlowController>> flowControllers)
    {
        // Dynamic Ingress Flow Control via per-worker FlowControllers
        bool anyThrottled = false;
        for (std::size_t i = 0; i < queues.size() && i < flowControllers.size(); ++i) {
            if (flowControllers[i] && flowControllers[i]->update(queues[i]->size())) {
                anyThrottled = true;
            }
        }

        if (anyThrottled) {
            if (!ctx.channel.isIngressPaused()) {
                ctx.channel.pauseIngress();
                ctx.ingressPauseCounter.increment();
            }
        } else if (ctx.channel.isIngressPaused()) {
            ctx.channel.resumeIngress();
            ctx.ingressResumeCounter.increment();
        }
        if (ctx.channel.isIngressPaused()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return true;
        }

        // Strict FIFO must inspect packet headers (IP/port) BEFORE choosing which worker SPSC queue to push to,
        // so we cannot write directly into a worker's SPSC ring before receiveBatch(). Instead, we pre-attach
        // BufferSlices so the kernel writes once into pool memory, then route each contiguous flow run to its worker.
        auto batchSlots = ctx.scratch.preparePooled(ctx.channel, ctx.bufferPool);

        auto result = ctx.channel.receiveBatch(batchSlots, ctx.timeout);

        const bool failed = channelFailed(ctx.channelName, result);
        const std::size_t received = result.isOk() ? result.unwrap() : result.unwrapErr().receivedCount;
        ctx.scratch.releaseUnusedFrom(received);
        if (failed && received == 0) {
            return false;
        }
        if (received == 0) {
            return !failed;
        }

        // Coalesce consecutive packets that hash to the same worker into a single pushBatch() call.
        const std::size_t numWorkers = queues.size();
        std::array<std::optional<::Backend::MessageView>, 16> parsedViews;
        std::size_t runStart = 0;
        while (runStart < received) {
            Common::Memory::ByteView firstSpan(batchSlots[runStart].filledSpan());
            const std::size_t workerIdx = computeFlowWorkerIndex(
                ctx.channelIdx,
                firstSpan,
                batchSlots[runStart].format(),
                numWorkers,
                runStart < parsedViews.size() ? &parsedViews[runStart] : nullptr);
            const std::size_t runEnd = findContiguousFlowRun(
                runStart,
                received,
                ctx.channelIdx,
                batchSlots,
                workerIdx,
                numWorkers,
                Common::Compat::span<std::optional<::Backend::MessageView>>(parsedViews.data(), parsedViews.size()));
            const std::size_t runCount = runEnd - runStart;

            auto populateTasks = [&](MessageTask& slot, std::size_t idx) {
                const std::size_t pktIdx = runStart + idx;
                const auto& preParsed = pktIdx < parsedViews.size() ? parsedViews[pktIdx] : std::nullopt;
                populateTaskFromSlot(slot, ctx.channelName, batchSlots[pktIdx], ctx.scratch.slice(pktIdx), preParsed);
            };
            // Each worker owns a dedicated SpscQueue. When the handler has only 1 input channel, this poller
            // thread is the sole producer for every worker queue (true 1-producer : 1-consumer per queue),
            // so we can use the lockless single-producer path without acquiring SpscQueue::m_producerMutex.
            // When the handler has multiple input channels, multiple poller threads can hash flows to the
            // same worker queue (MPSC), requiring the mutex-serialized pushBatch() path.
            if (ctx.singleInputChannel) {
                if (!queues[workerIdx]->tryPushBatchSingleProducer(runCount, populateTasks)) {
                    ctx.enqueueBlockingFallbackCounter.increment();
                    queues[workerIdx]->pushBatchSingleProducer(runCount, populateTasks, ctx.stoken);
                }
            } else {
                if (!queues[workerIdx]->tryPushBatch(runCount, populateTasks)) {
                    ctx.enqueueBlockingFallbackCounter.increment();
                    queues[workerIdx]->pushBatch(runCount, populateTasks, ctx.stoken);
                }
            }

            runStart = runEnd;
        }
        return !failed;
    }

} // namespace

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

    m_workerQueues.reserve(m_numWorkerThreads);
    m_workerFlowControllers.reserve(m_numWorkerThreads);
    for (std::size_t i = 0; i < m_numWorkerThreads; ++i) {
        m_workerQueues.emplace_back(std::make_unique<QueueType>());
        m_workerFlowControllers.emplace_back(std::make_unique<Common::Net::FlowController>(QueueType::BufferCapacity));
    }

    if (!m_strictFifo) {
        m_sharedQueue = std::make_unique<SharedQueueType>();
        m_sharedFlowController = std::make_unique<Common::Net::FlowController>(SharedQueueType::BufferCapacity);
    }
}

void ThreadPoolStrategy::setStrictFifo(bool enable) noexcept
{
    m_strictFifo = enable;
    if (!enable && !m_sharedQueue) {
        m_sharedQueue = std::make_unique<SharedQueueType>();
        m_sharedFlowController = std::make_unique<Common::Net::FlowController>(SharedQueueType::BufferCapacity);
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
    m_bufferPool = handler.backend().bufferPool();
    constexpr Handler::IHandler::Timeout channelTimeout { 50 };

    const auto channelCount = handler.inputChannelCount();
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

    // 1. Launch pool worker threads with partitioned queues
    for (std::size_t i = 0; i < m_numWorkerThreads; ++i) {
        m_workerThreads.emplace_back([this, &handler, i](Common::Compat::stop_token stoken) {
            auto& myQueue = *m_workerQueues[i];
            std::size_t invalidEnvelopeCount = 0;

            if (m_sharedQueue) {
                std::array<MessageTask, 16> batchTasks;
                std::uint32_t idleSpins = 0;
                auto drainSharedOnce = [&]() -> std::size_t {
                    std::size_t loaded = 0;
                    std::size_t count = m_sharedQueue->popBatch(16, [&](MessageTask&& task) {
                        batchTasks[loaded++] = std::move(task);
                    });
                    if (count > 0) {
                        drainWorkerTasks(
                            handler,
                            Common::Compat::span<const MessageTask>(batchTasks.data(), count),
                            invalidEnvelopeCount,
                            m_serializeHandlerAccess ? &m_handlerMutex : nullptr);
                    }
                    return count;
                };

                while (!stoken.stop_requested()) {
                    if (drainSharedOnce() > 0) {
                        idleSpins = 0;
                    } else {
                        if (++idleSpins < 64) {
                            std::this_thread::yield();
                        } else {
                            std::this_thread::sleep_for(std::chrono::microseconds(200));
                        }
                    }
                }
                while (drainSharedOnce() > 0) { }
                return;
            }

            while (!stoken.stop_requested()) {
                myQueue.drainContiguous(
                    16,
                    [this, &handler, &invalidEnvelopeCount](Common::Compat::span<const MessageTask> tasks) {
                        drainWorkerTasks(
                            handler,
                            tasks,
                            invalidEnvelopeCount,
                            m_serializeHandlerAccess ? &m_handlerMutex : nullptr);
                    },
                    stoken);
            }
            while (myQueue.tryDrainContiguous(
                       16,
                       [this, &handler, &invalidEnvelopeCount](Common::Compat::span<const MessageTask> tasks) {
                           drainWorkerTasks(
                               handler,
                               tasks,
                               invalidEnvelopeCount,
                               m_serializeHandlerAccess ? &m_handlerMutex : nullptr);
                       })
                > 0) { }
        });
    }

    // 2. Launch channel poller threads to enqueue message tasks
    const bool enforceFifo = m_strictFifo;
    const bool singleInputChannel = (channelCount <= 1);
    std::size_t channelIdx = 0;
    handler.forEachInputChannel([this, channelTimeout, enforceFifo, singleInputChannel, &channelIdx, enqueueBlockingFallbackCounter, ingressPauseCounter, ingressResumeCounter](::Backend::IInputChannel& channel) {
        auto* channelPtr = &channel;
        const auto currentChannelIdx = channelIdx++;
        m_channelThreads.emplace_back([this, channelName = channel.name(), channelPtr, currentChannelIdx, singleInputChannel, channelTimeout, enforceFifo, enqueueBlockingFallbackCounter, ingressPauseCounter, ingressResumeCounter](Common::Compat::stop_token stoken) {
            Detail::IngressBatchScratch<16> scratch;

            while (!stoken.stop_requested() && m_running.load(std::memory_order_acquire)) {
                PollerContext ctx {
                    channelName,
                    *channelPtr,
                    currentChannelIdx,
                    singleInputChannel,
                    m_bufferPool,
                    scratch,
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
    for (auto& t : m_channelThreads) {
        if (t.joinable()) {
            t.join();
        }
    }
    m_channelThreads.clear();

    if (m_stepThread.joinable()) {
        m_stepThread.join();
    }

    for (auto& t : m_workerThreads) {
        if (t.joinable()) {
            t.join();
        }
    }
    m_workerThreads.clear();
}

bool ThreadPoolStrategy::isRunning() const noexcept
{
    return m_running.load(std::memory_order_acquire);
}

} // namespace Core::Threading
