#include "core/telemetry/MetricsRegistry.hpp"
#include <array>
#include <fmt/core.h>
#include <iterator>

namespace Core::Telemetry {

namespace {

    void appendCounterPrometheus(std::string& out, const Counter& c)
    {
        if (!c.help().empty()) {
            fmt::format_to(std::back_inserter(out), "# HELP {} {}\n", c.name(), c.help());
        }
        fmt::format_to(std::back_inserter(out), "# TYPE {} counter\n", c.name());
        fmt::format_to(std::back_inserter(out), "{} {}\n", c.name(), c.value());
    }

    void appendGaugePrometheus(std::string& out, const Gauge& g)
    {
        if (!g.help().empty()) {
            fmt::format_to(std::back_inserter(out), "# HELP {} {}\n", g.name(), g.help());
        }
        fmt::format_to(std::back_inserter(out), "# TYPE {} gauge\n", g.name());
        fmt::format_to(std::back_inserter(out), "{} {}\n", g.name(), g.value());
    }

    void appendHistogramPrometheus(std::string& out, const Histogram& h)
    {
        if (!h.help().empty()) {
            fmt::format_to(std::back_inserter(out), "# HELP {} {}\n", h.name(), h.help());
        }
        fmt::format_to(std::back_inserter(out), "# TYPE {} histogram\n", h.name());

        const auto snap = h.snapshot();
        for (const auto& [le, count] : snap.buckets) {
            fmt::format_to(std::back_inserter(out), "{}_bucket{{le=\"{:.3f}\"}} {}\n", h.name(), le, count);
        }
        fmt::format_to(std::back_inserter(out), "{}_bucket{{le=\"+Inf\"}} {}\n", h.name(), snap.count);
        fmt::format_to(std::back_inserter(out), "{}_sum {:.6f}\n", h.name(), snap.sum);
        fmt::format_to(std::back_inserter(out), "{}_count {}\n", h.name(), snap.count);
    }

} // namespace

MetricsRegistry& MetricsRegistry::instance()
{
    static MetricsRegistry s_instance;
    return s_instance;
}

MetricsRegistry::MetricsRegistry()
    : m_messagesIngressTotal("messages_ingress_total", "Total messages received at ingress")
    , m_bytesIngressTotal("bytes_ingress_total", "Total bytes received at ingress")
    , m_messagesDroppedTotal("messages_dropped_total", "Total malformed messages dropped")
    , m_dlqOverflowDroppedTotal("dlq_overflow_dropped_total", "Total dropped messages lost due to full reject channel")
    , m_enqueueBlockingFallbacksTotal(
          "queue_enqueue_blocking_fallbacks_total",
          "Queue enqueue attempts that required the blocking path because capacity was unavailable or a producer was contending")
    , m_ingressPauseEventsTotal(
          "ingress_backpressure_pause_events_total",
          "Total number of times channel ingress was paused due to downstream queue saturation exceeding high watermark")
    , m_ingressResumeEventsTotal(
          "ingress_backpressure_resume_events_total",
          "Total number of times channel ingress was resumed after downstream queues cleared below low watermark")
    , m_messageProcessingDurationUs(Histogram::defaultLatency(
          "message_processing_duration_us",
          "Message transit and processing duration in microseconds"))
{
}

MetricsRegistry::~MetricsRegistry() = default;

Counter* MetricsRegistry::findBuiltInCounter(std::string_view name) noexcept
{
    if (name == m_messagesIngressTotal.name()) {
        return &m_messagesIngressTotal;
    }
    if (name == m_bytesIngressTotal.name()) {
        return &m_bytesIngressTotal;
    }
    if (name == m_messagesDroppedTotal.name()) {
        return &m_messagesDroppedTotal;
    }
    if (name == m_dlqOverflowDroppedTotal.name()) {
        return &m_dlqOverflowDroppedTotal;
    }
    if (name == m_enqueueBlockingFallbacksTotal.name()) {
        return &m_enqueueBlockingFallbacksTotal;
    }
    if (name == m_ingressPauseEventsTotal.name()) {
        return &m_ingressPauseEventsTotal;
    }
    if (name == m_ingressResumeEventsTotal.name()) {
        return &m_ingressResumeEventsTotal;
    }
    return nullptr;
}

Histogram* MetricsRegistry::findBuiltInHistogram(std::string_view name) noexcept
{
    if (name == m_messageProcessingDurationUs.name()) {
        return &m_messageProcessingDurationUs;
    }
    return nullptr;
}

Counter& MetricsRegistry::counter(std::string_view name, std::string_view help)
{
    if (auto* builtIn = findBuiltInCounter(name)) {
        return *builtIn;
    }

    std::lock_guard lock(m_mutex);
    auto it = m_counters.find(name);
    if (it != m_counters.end()) {
        return it->second;
    }
    auto [insertedIt, _] = m_counters.try_emplace(std::string(name), std::string(name), std::string(help));
    return insertedIt->second;
}

Gauge& MetricsRegistry::gauge(std::string_view name, std::string_view help)
{
    std::lock_guard lock(m_mutex);
    auto it = m_gauges.find(name);
    if (it != m_gauges.end()) {
        return it->second;
    }
    auto [insertedIt, _] = m_gauges.try_emplace(std::string(name), std::string(name), std::string(help));
    return insertedIt->second;
}

Histogram& MetricsRegistry::histogram(std::string_view name, std::string_view help, Common::Compat::span<const double> bucketBounds)
{
    if (auto* builtIn = findBuiltInHistogram(name)) {
        return *builtIn;
    }

    std::lock_guard lock(m_mutex);
    auto it = m_histograms.find(name);
    if (it != m_histograms.end()) {
        return it->second;
    }
    auto [insertedIt, _] = m_histograms.try_emplace(std::string(name), std::string(name), std::string(help), bucketBounds);
    return insertedIt->second;
}

Histogram& MetricsRegistry::latencyHistogram(std::string_view name, std::string_view help)
{
    if (auto* builtIn = findBuiltInHistogram(name)) {
        return *builtIn;
    }

    std::lock_guard lock(m_mutex);
    auto it = m_histograms.find(name);
    if (it != m_histograms.end()) {
        return it->second;
    }
    auto [insertedIt, _] = m_histograms.try_emplace(std::string(name), Histogram::defaultLatency(std::string(name), std::string(help)));
    return insertedIt->second;
}

Counter& MetricsRegistry::messagesIngressCounter() noexcept
{
    return m_messagesIngressTotal;
}

Counter& MetricsRegistry::bytesIngressCounter() noexcept
{
    return m_bytesIngressTotal;
}

Counter& MetricsRegistry::messagesDroppedCounter() noexcept
{
    return m_messagesDroppedTotal;
}

Counter& MetricsRegistry::dlqOverflowDroppedCounter() noexcept
{
    return m_dlqOverflowDroppedTotal;
}

Counter& MetricsRegistry::enqueueBlockingFallbacksCounter() noexcept
{
    return m_enqueueBlockingFallbacksTotal;
}

Counter& MetricsRegistry::ingressPauseEventsCounter() noexcept
{
    return m_ingressPauseEventsTotal;
}

Counter& MetricsRegistry::ingressResumeEventsCounter() noexcept
{
    return m_ingressResumeEventsTotal;
}

Histogram& MetricsRegistry::messageProcessingLatencyHistogram() noexcept
{
    return m_messageProcessingDurationUs;
}

void MetricsRegistry::clear()
{
    m_messagesIngressTotal.reset();
    m_bytesIngressTotal.reset();
    m_messagesDroppedTotal.reset();
    m_dlqOverflowDroppedTotal.reset();
    m_enqueueBlockingFallbacksTotal.reset();
    m_ingressPauseEventsTotal.reset();
    m_ingressResumeEventsTotal.reset();
    m_messageProcessingDurationUs.reset();

    std::lock_guard lock(m_mutex);
    m_counters.clear();
    m_gauges.clear();
    m_histograms.clear();
}

void MetricsRegistry::visit(IMetricVisitor& visitor) const
{
    std::lock_guard lock(m_mutex);

    const std::array<const Counter*, 7> builtInCounters {
        &m_messagesIngressTotal,
        &m_bytesIngressTotal,
        &m_messagesDroppedTotal,
        &m_dlqOverflowDroppedTotal,
        &m_enqueueBlockingFallbacksTotal,
        &m_ingressPauseEventsTotal,
        &m_ingressResumeEventsTotal,
    };
    for (const Counter* c : builtInCounters) {
        if (c->value() > 0) {
            visitor.visitCounter(*c);
        }
    }

    for (const auto& [_, c] : m_counters) {
        visitor.visitCounter(c);
    }

    for (const auto& [_, g] : m_gauges) {
        visitor.visitGauge(g);
    }

    if (m_messageProcessingDurationUs.count() > 0) {
        visitor.visitHistogram(m_messageProcessingDurationUs);
    }

    for (const auto& [_, h] : m_histograms) {
        visitor.visitHistogram(h);
    }
}

std::string MetricsRegistry::toPrometheus() const
{
    struct PrometheusVisitor final : IMetricVisitor {
        std::string out;

        PrometheusVisitor()
        {
            out.reserve(4096);
        }

        void visitCounter(const Counter& c) override
        {
            appendCounterPrometheus(out, c);
        }

        void visitGauge(const Gauge& g) override
        {
            appendGaugePrometheus(out, g);
        }

        void visitHistogram(const Histogram& h) override
        {
            appendHistogramPrometheus(out, h);
        }
    };

    PrometheusVisitor visitor;
    visit(visitor);
    return std::move(visitor.out);
}

} // namespace Core::Telemetry
