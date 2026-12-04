#pragma once

#include "backend/message/IngressFrame.hpp"
#include "common/compat/Jthread.hpp"
#include "common/net/FlowController.hpp"
#include "common/queue/ConcurrentQueue.hpp"
#include "core/threading/IExecutionStrategy.hpp"
#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace Core::Threading {

/**
 * @brief Thread-pool based execution strategy.
 *
 * Dedicated polling threads read zero-copy `IngressFrame` descriptors from input channels
 * and bulk-enqueue them onto partitioned per-worker queues (`strictFifo = true`) or a shared
 * queue (`strictFifo = false`) backed directly by `Common::Queue::BlockingConcurrentQueue`
 * with explicit per-thread producer/consumer tokens. Handler access serialization can be
 * enabled when callbacks and step() must not overlap.
 */
class ThreadPoolStrategy : public IExecutionStrategy {
public:
    static constexpr std::size_t WorkerQueueCapacity = 1024;
    static constexpr std::size_t SharedQueueCapacity = 4096;

    /**
     * @brief Constructs ThreadPoolStrategy with a specified number of worker threads.
     *
     * @param numWorkerThreads Number of pool workers. Defaults to hardware concurrency.
     * @param strictFifo When true (default), messages from the same client flow/channel are pinned to the same worker via dedicated per-worker queues to guarantee strict FIFO ordering. When false, incoming tasks are enqueued onto a shared lock-free queue where worker threads consume them concurrently for unconstrained parallel throughput.
     * @param serializeHandlerAccess When true, processBatch() and step() calls are serialized.
     */
    explicit ThreadPoolStrategy(
        std::size_t numWorkerThreads = 0,
        bool strictFifo = true,
        bool serializeHandlerAccess = false);
    ~ThreadPoolStrategy() override;

    /**
     * @brief Enables or disables strict per-flow/channel FIFO ordering.
     */
    void setStrictFifo(bool enable) noexcept;

    /**
     * @brief Returns whether strict FIFO ordering is enabled.
     */
    [[nodiscard]] bool isStrictFifo() const noexcept;

    void start(Handler::IHandler& handler) override;
    void stop() override;
    void wait() override;
    [[nodiscard]] bool isRunning() const noexcept override;
    [[nodiscard]] bool hadFatalError() const noexcept override;

private:
    void prepareWorkerQueues(std::size_t explicitProducers);
    void prepareSharedQueue(std::size_t explicitProducers);

    std::size_t m_numWorkerThreads;
    bool m_strictFifo { true };
    const bool m_serializeHandlerAccess;
    std::mutex m_handlerMutex;
    std::atomic<bool> m_running { false };
    std::atomic<bool> m_fatalError { false };
    std::atomic<std::size_t> m_activeChannels { 0 };

    using FrameQueue = Common::Queue::BlockingConcurrentQueue<::Backend::IngressFrame>;
    std::vector<std::unique_ptr<FrameQueue>> m_workerQueues;

    std::unique_ptr<FrameQueue> m_sharedQueue;
    std::vector<std::string> m_channelNames;

    std::vector<Common::Compat::jthread> m_channelThreads;
    std::vector<Common::Compat::jthread> m_workerThreads;
    Common::Compat::jthread m_stepThread;
};

} // namespace Core::Threading
