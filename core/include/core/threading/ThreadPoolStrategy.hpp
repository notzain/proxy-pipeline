#pragma once

#include "backend/message/IngressFrame.hpp"
#include "common/compat/Jthread.hpp"
#include "common/net/FlowController.hpp"
#include "common/queue/MpmcQueue.hpp"
#include "common/queue/SpscQueue.hpp"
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
 * and enqueue them onto partitioned SPSC queues (`strictFifo = true`) or a shared MPMC queue
 * (`strictFifo = false`). A fixed-size pool of worker threads consumes and processes
 * the frames concurrently. Handler access serialization can be enabled when callbacks
 * and step() must not overlap.
 */
class ThreadPoolStrategy : public IExecutionStrategy {
public:
    /**
     * @brief Constructs ThreadPoolStrategy with a specified number of worker threads.
     *
     * @param numWorkerThreads Number of pool workers. Defaults to hardware concurrency.
     * @param strictFifo When true (default), messages from the same client flow/channel are pinned to the same worker via dedicated per-worker SPSC queues to guarantee strict FIFO ordering. When false, incoming tasks are enqueued onto a shared lock-free MPMC queue where worker threads consume them concurrently for unconstrained parallel throughput.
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

private:
    void ensureWorkerQueues();
    void ensureSharedQueue();

    std::size_t m_numWorkerThreads;
    bool m_strictFifo { true };
    const bool m_serializeHandlerAccess;
    std::mutex m_handlerMutex;
    std::atomic<bool> m_running { false };

    using QueueType = Common::Queue::SpscQueue<::Backend::IngressFrame, 1024>;
    std::vector<std::unique_ptr<QueueType>> m_workerQueues;
    std::vector<std::unique_ptr<Common::Net::FlowController>> m_workerFlowControllers;

    using SharedQueueType = Common::Queue::MpmcQueue<::Backend::IngressFrame, 4096>;
    std::unique_ptr<SharedQueueType> m_sharedQueue;
    std::unique_ptr<Common::Net::FlowController> m_sharedFlowController;
    std::vector<std::string> m_channelNames;

    std::vector<Common::Compat::jthread> m_channelThreads;
    std::vector<Common::Compat::jthread> m_workerThreads;
    Common::Compat::jthread m_stepThread;
};

} // namespace Core::Threading
