#pragma once

#include "common/io/UniqueFd.hpp"
#include "core/telemetry/IMetricsExporter.hpp"
#include "core/telemetry/MetricsRegistry.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>

namespace Core::Telemetry {

/**
 * @brief Exporter sending telemetry metrics as batched StatsD UDP datagrams over the network.
 *
 * Uses `MetricsRegistry::visit()` directly and packs multiple StatsD metric lines into
 * MTU-safe UDP datagrams (up to `MaxDatagramBytes` per packet) to avoid per-metric syscalls.
 */
class StatsDExporter : public IMetricsExporter {
public:
    static constexpr std::size_t MaxDatagramBytes = 1400;

    /**
     * @brief Constructs exporter for target StatsD / DogStatsD agent.
     *
     * @param host Target host (IPv4, e.g. "127.0.0.1").
     * @param port Target UDP port (typically 8125).
     * @param prefix Metric prefix prepended to all metric names (e.g. "proxy").
     * @param registry Reference to metrics registry to scrape.
     */
    StatsDExporter(
        std::string host,
        uint16_t port,
        std::string prefix = "proxy",
        MetricsRegistry& registry = MetricsRegistry::instance());

    ~StatsDExporter() override;

    StatsDExporter(const StatsDExporter&) = delete;
    StatsDExporter& operator=(const StatsDExporter&) = delete;

    /**
     * @brief Starts periodic flushing thread.
     */
    void start(std::chrono::milliseconds interval = std::chrono::seconds(1)) override;

    /**
     * @brief Stops periodic flushing thread.
     */
    void stop() override;

    /**
     * @brief Immediately serializes and transmits current registry metrics in batched UDP datagrams.
     */
    void flushNow() override;

    /**
     * @brief Sends a standalone metric directly to StatsD without registering.
     */
    void sendCount(std::string_view metric, int64_t count);
    void sendGauge(std::string_view metric, int64_t value);
    void sendTiming(std::string_view metric, double milliseconds);

private:
    std::string m_host;
    uint16_t m_port;
    std::string m_prefix;
    MetricsRegistry& m_registry;

    Common::Io::UniqueFd m_socketFd;
    std::atomic<bool> m_running { false };
    std::mutex m_stopMutex;
    std::condition_variable m_stopCv;
    std::thread m_worker;

    std::mutex m_flushMutex;
    std::unordered_map<std::string, std::uint64_t> m_lastCounterValues;

    void initSocket();
    void sendRaw(std::string_view payload);
    std::uint64_t computeCounterDelta(std::string_view metricKey, std::uint64_t current);
};

} // namespace Core::Telemetry
