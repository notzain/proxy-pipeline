#pragma once

#include "core/config/Configuration.hpp"
#include "core/handler/ExecutionModel.hpp"
#include "core/handler/IHandler.hpp"
#include "core/handler/PosixSignalManager.hpp"
#include "core/telemetry/IMetricsExporter.hpp"
#include "core/threading/IExecutionStrategy.hpp"
#include <atomic>
#include <chrono>
#include <memory>

namespace Core::Handler {

/**
 * @brief Manages the execution lifecycle, concurrency strategy, POSIX signal handling,
 * and telemetry exporter for an IHandler instance.
 */
class HandlerRunner {
public:
    /**
     * @brief Constructs a HandlerRunner bound to a target handler.
     *
     * @param handler The message handler to orchestrate.
     */
    explicit HandlerRunner(IHandler& handler) noexcept;

    /**
     * @brief Destructor. Stops and waits for active strategies and unregisters signals.
     */
    ~HandlerRunner();

    HandlerRunner(const HandlerRunner&) = delete;
    HandlerRunner& operator=(const HandlerRunner&) = delete;
    HandlerRunner(HandlerRunner&&) = delete;
    HandlerRunner& operator=(HandlerRunner&&) = delete;

    /**
     * @brief Configures the handler and initializes telemetry from the given configuration.
     *
     * @param config Strongly-typed configuration store.
     * @return true If handler configuration succeeded, false otherwise.
     */
    bool configure(const Config::Configuration& config);

    /**
     * @brief Configures live Telemetry StatsD exporter from the configuration.
     *
     * @param config Configuration containing telemetry.statsd.* / telemetry.* settings.
     */
    void configureTelemetry(const Config::Configuration& config);

    /**
     * @brief Configures global logging level and source-location options from configuration.
     *
     * @param config Configuration store containing optional `log.*` keys.
     */
    void configureLogging(const Config::Configuration& config);

    /**
     * @brief Sets the concurrency execution model using the ExecutionModel variant.
     *
     * @param model Variant representing SequentialModel, DedicatedThreadModel, or ThreadPoolModel.
     */
    void setExecutionModel(const ExecutionModel& model);

    /**
     * @brief Injects a custom execution strategy directly.
     *
     * @param strategy Custom implementation of IExecutionStrategy.
     */
    void setExecutionStrategy(std::unique_ptr<Threading::IExecutionStrategy> strategy);

    /**
     * @brief Starts the message polling loop synchronously.
     *
     * Configures default strategy and signal handlers, blocks until stop() is invoked or SIGINT/SIGTERM is received.
     */
    void start();

    /**
     * @brief Starts the message polling loop asynchronously without blocking the caller.
     *
     * @param registerSignals When true (default), registers POSIX signal handlers (SIGINT/SIGTERM) exclusively.
     */
    void startAsync(bool registerSignals = true);

    /**
     * @brief Blocks until the execution strategy finishes running.
     */
    void wait();

    /**
     * @brief Signals the execution strategy to terminate.
     *
     * Shutdown is requested asynchronously and applied by the runner coordinator.
     */
    void stop();

    /**
     * @brief Applies `PROXY_LOG_LEVEL` from the process environment if set.
     *
     * Call early in `main()` before startup logs so CLI/environment overrides take effect immediately.
     */
    static void applyEnvironmentLogLevel();

    /**
     * @brief Checks whether the runner event loop is currently active.
     */
    [[nodiscard]] bool isRunning() const noexcept;

    /**
     * @brief Returns true if the execution strategy terminated due to a fatal error or unhandled exception.
     */
    [[nodiscard]] bool hadFatalError() const noexcept;

private:
    IHandler& m_handler;
    std::unique_ptr<Threading::IExecutionStrategy> m_strategy;
    std::unique_ptr<Telemetry::IMetricsExporter> m_telemetryExporter;
    std::chrono::milliseconds m_readyTimeout { 2000 };
    std::atomic<bool> m_stopRequested { false };
    PosixSignalManager::Subscription m_signalSubscription;

    void ensureStrategy();
    void waitForOutputChannelsReady(bool registerSignals);
};

} // namespace Core::Handler
