#pragma once

#include "common/compat/Span.hpp"
#include "core/telemetry/Counter.hpp"
#include "core/telemetry/Gauge.hpp"
#include "core/telemetry/Histogram.hpp"
#include "core/telemetry/IMetricVisitor.hpp"
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>

namespace Core::Telemetry {

/**
 * @brief Thread-safe central registry of application telemetry metrics.
 *
 * Built-in hot-path metrics (`messages_ingress_total`, `bytes_ingress_total`,
 * `messages_dropped_total`, `dlq_overflow_dropped_total`, backpressure counters,
 * and `message_processing_duration_us`) live directly as members so worker threads
 * can update them with zero mutex locks, zero heap allocations, and stable references
 * across `clear()`. Custom metrics use transparent `std::string_view` lookup.
 */
class MetricsRegistry {
public:
    static MetricsRegistry& instance();

    MetricsRegistry();
    ~MetricsRegistry();

    MetricsRegistry(const MetricsRegistry&) = delete;
    MetricsRegistry& operator=(const MetricsRegistry&) = delete;

    /**
     * @brief Gets or registers a Counter.
     */
    Counter& counter(std::string_view name, std::string_view help = "");

    /**
     * @brief Gets or registers a Gauge.
     */
    Gauge& gauge(std::string_view name, std::string_view help = "");

    /**
     * @brief Gets or registers a Histogram with custom bucket bounds.
     */
    Histogram& histogram(std::string_view name, std::string_view help, Common::Compat::span<const double> bucketBounds);

    /**
     * @brief Gets or registers a default latency Histogram.
     */
    Histogram& latencyHistogram(std::string_view name, std::string_view help = "");

    /// @name Lock-free built-in hot-path metric accessors (stable across `clear()`).
    /// @{
    [[nodiscard]] Counter& messagesIngressCounter() noexcept;
    [[nodiscard]] Counter& bytesIngressCounter() noexcept;
    [[nodiscard]] Counter& messagesDroppedCounter() noexcept;
    [[nodiscard]] Counter& dlqOverflowDroppedCounter() noexcept;
    [[nodiscard]] Counter& enqueueBlockingFallbacksCounter() noexcept;
    [[nodiscard]] Counter& ingressPauseEventsCounter() noexcept;
    [[nodiscard]] Counter& ingressResumeEventsCounter() noexcept;
    [[nodiscard]] Histogram& messageProcessingLatencyHistogram() noexcept;
    /// @}

    /**
     * @brief Visits all active built-in and custom registered metrics under the registry lock.
     */
    void visit(IMetricVisitor& visitor) const;

    /**
     * @brief Formats all registered metrics into Prometheus exposition text format.
     */
    [[nodiscard]] std::string toPrometheus() const;

    /**
     * @brief Resets built-in metrics in place and clears all custom registered metrics.
     */
    void clear();

private:
    Counter* findBuiltInCounter(std::string_view name) noexcept;
    Histogram* findBuiltInHistogram(std::string_view name) noexcept;

    Counter m_messagesIngressTotal;
    Counter m_bytesIngressTotal;
    Counter m_messagesDroppedTotal;
    Counter m_dlqOverflowDroppedTotal;
    Counter m_enqueueBlockingFallbacksTotal;
    Counter m_ingressPauseEventsTotal;
    Counter m_ingressResumeEventsTotal;
    Histogram m_messageProcessingDurationUs;

    mutable std::mutex m_mutex;
    std::map<std::string, Counter, std::less<>> m_counters;
    std::map<std::string, Gauge, std::less<>> m_gauges;
    std::map<std::string, Histogram, std::less<>> m_histograms;
};

} // namespace Core::Telemetry
