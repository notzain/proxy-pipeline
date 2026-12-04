#pragma once

#include "common/compat/Jthread.hpp"
#include "core/threading/IExecutionStrategy.hpp"
#include <atomic>
#include <cstddef>

namespace Core::Threading {

/**
 * @brief Single-threaded round-robin execution strategy.
 *
 * Iterates through registered input channels sequentially in a worker thread,
 * polling each with a small timeout, dispatching messages, and invoking step().
 */
class SequentialStrategy : public IExecutionStrategy {
public:
    static constexpr std::size_t DefaultMaxBatchSize = 128;

    explicit SequentialStrategy(std::size_t maxBatchSize = DefaultMaxBatchSize) noexcept;
    ~SequentialStrategy() override;

    void start(Handler::IHandler& handler) override;
    void stop() override;
    void wait() override;
    [[nodiscard]] bool isRunning() const noexcept override;
    [[nodiscard]] bool hadFatalError() const noexcept override;

private:
    std::size_t m_maxBatchSize;
    std::atomic<bool> m_running { false };
    std::atomic<bool> m_fatalError { false };
    Common::Compat::jthread m_workerThread;
};

} // namespace Core::Threading
