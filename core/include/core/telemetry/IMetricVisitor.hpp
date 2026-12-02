#pragma once

namespace Core::Telemetry {

class Counter;
class Gauge;
class Histogram;

/**
 * @brief Typed visitor interface for iterating metrics inside `MetricsRegistry`
 *        without intermediate text serialization.
 */
class IMetricVisitor {
public:
    virtual ~IMetricVisitor() = default;

    virtual void visitCounter(const Counter& counter) = 0;
    virtual void visitGauge(const Gauge& gauge) = 0;
    virtual void visitHistogram(const Histogram& histogram) = 0;
};

} // namespace Core::Telemetry
