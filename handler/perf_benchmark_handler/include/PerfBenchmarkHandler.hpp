#pragma once

#include "core/handler/IHandler.hpp"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>

namespace Proxy::Handler {

/**
 * @brief High-performance sink handler measuring throughput (msg/s), bandwidth (MiB/s),
 *        and end-to-end latency from message ingress timestamps.
 *
 * Designed as the C++ counterpart to the Rust `PerfSinkHandler`:
 * - Tracks cumulative totals across the entire benchmark run starting on the first message.
 * - Tracks sliding-window counters reset on each `step()` reporting interval.
 * - Prints a definitive summary to `stderr` once `perf.target_count` is reached (if > 0).
 */
class PerfBenchmarkHandler : public Core::Handler::IHandler {
public:
    /**
     * @brief Constructs a PerfBenchmarkHandler bound to a sink topology.
     *
     * @param backend Transport backend used to create and bind the input channel.
     */
    explicit PerfBenchmarkHandler(::Backend::IBackend& backend) noexcept;

    ~PerfBenchmarkHandler() override = default;

    /**
     * @brief Reports ExternalEgress role in pipeline topology.
     */
    [[nodiscard]] Core::Handler::HandlerRole role() const noexcept override
    {
        return Core::Handler::HandlerRole::ExternalEgress;
    }

    /**
     * @brief Consumes a single message, updating cumulative and window benchmark metrics.
     */
    [[nodiscard]] Backend::MessageResult onMessageReceived(
        std::string_view channelName,
        const Backend::MessageView& message) override;

    /**
     * @brief Consumes a batch of messages in a single atomic accumulation pass.
     */
    void onBatchReceived(
        std::string_view channelName,
        Common::Compat::span<const Backend::MessageView> messages,
        Common::Compat::span<Backend::MessageResult> outResults) override;

    /**
     * @brief Emits periodic window telemetry when the configured interval has elapsed.
     */
    Core::Handler::StepAction step() override;

    /// @name Observability & Test Accessors
    /// @{
    [[nodiscard]] std::uint64_t totalReceived() const noexcept
    {
        return m_totalReceived.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t totalBytes() const noexcept
    {
        return m_totalBytesCumulative.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t latencySamples() const noexcept
    {
        return m_latencySamplesCumulative.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t latencySumNs() const noexcept
    {
        return m_latencySumNsCumulative.load(std::memory_order_relaxed);
    }
    [[nodiscard]] bool summaryPrinted() const noexcept
    {
        return m_summaryPrinted.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t reportIntervalMs() const noexcept { return m_reportIntervalMs; }
    [[nodiscard]] std::uint64_t targetCount() const noexcept { return m_targetCount; }
    [[nodiscard]] bool exitOnTarget() const noexcept { return m_exitOnTarget; }
    [[nodiscard]] std::string_view detectedBacking() const noexcept;
    /// @}

    /// @name Human-Readable Formatting Helpers
    /// @{
    [[nodiscard]] static std::string formatUint64Grouped(std::uint64_t value);
    [[nodiscard]] static std::string formatDoubleGrouped(double value, int decimals);
    [[nodiscard]] static std::string formatBytes(double bytes);
    [[nodiscard]] static std::string formatBandwidth(double bytesPerSec);
    [[nodiscard]] static std::string formatDurationNs(double ns);
    /// @}

protected:
    /**
     * @brief Reads `perf.interval_ms` (default 1000) and `perf.target_count` (default 0).
     */
    bool onConfigure(const Core::Config::Configuration& config) override;

private:
    void recordBackingIfUnset(const Backend::MessageView& message) noexcept;

    void recordBatchMetrics(
        std::uint64_t count,
        std::uint64_t bytes,
        std::uint64_t latencySumNs,
        std::uint64_t latencySamples);

    void printFinalSummary();

    // Cumulative metrics across the entire benchmark run
    std::atomic<std::uint64_t> m_totalReceived { 0 };
    std::atomic<std::uint64_t> m_totalBytesCumulative { 0 };
    std::atomic<std::uint64_t> m_latencySumNsCumulative { 0 };
    std::atomic<std::uint64_t> m_latencySamplesCumulative { 0 };

    std::once_flag m_startOnce;
    std::chrono::steady_clock::time_point m_benchmarkStart { };
    std::atomic<bool> m_hasStarted { false };
    std::atomic<bool> m_summaryPrinted { false };
    std::atomic<const char*> m_backingLabel { nullptr };

    // Window metrics for intermediate heartbeat
    std::atomic<std::uint64_t> m_msgCountWindow { 0 };
    std::atomic<std::uint64_t> m_bytesWindow { 0 };
    std::atomic<std::uint64_t> m_latencySumNsWindow { 0 };
    std::atomic<std::uint64_t> m_latencySamplesWindow { 0 };

    std::mutex m_windowMutex;
    std::chrono::steady_clock::time_point m_lastWindowReport { std::chrono::steady_clock::now() };
    bool m_firstStep { true };

    std::uint64_t m_reportIntervalMs { 1000 };
    std::uint64_t m_targetCount { 0 };
    bool m_exitOnTarget { false };
};

} // namespace Proxy::Handler
