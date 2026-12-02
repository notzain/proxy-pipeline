#pragma once

#include <chrono>

namespace Core::Telemetry {

/**
 * @brief Abstract interface for periodic telemetry metric exporters.
 *
 * Decouples `HandlerRunner` from concrete wire protocols (e.g. StatsD, Prometheus push, OTLP).
 */
class IMetricsExporter {
public:
    virtual ~IMetricsExporter() = default;

    /**
     * @brief Starts periodic metric flushing at the given interval.
     */
    virtual void start(std::chrono::milliseconds interval = std::chrono::seconds(1)) = 0;

    /**
     * @brief Stops periodic metric flushing and joins any background thread.
     */
    virtual void stop() = 0;

    /**
     * @brief Immediately exports a snapshot of the registry.
     */
    virtual void flushNow() = 0;
};

} // namespace Core::Telemetry
