#include "PerfBenchmarkHandler.hpp"

#include "backend/message/MessageView.hpp"
#include "common/compat/Time.hpp"
#include "core/config/Configuration.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <fmt/core.h>
#include <typeinfo>

namespace Proxy::Handler {

namespace {

    std::string groupDigitsWithApostrophe(std::string_view digits)
    {
        std::string out;
        out.reserve(digits.size() + digits.size() / 3);
        for (std::size_t i = 0; i < digits.size(); ++i) {
            const std::size_t remaining = digits.size() - i;
            if (i > 0 && remaining % 3 == 0) {
                out.push_back('\'');
            }
            out.push_back(digits[i]);
        }
        return out;
    }

    std::string_view deduceBackendName(const ::Backend::IBackend& backend) noexcept
    {
        const std::string_view typeName = typeid(backend).name();
        if (typeName.find("ShmBackend") != std::string_view::npos) {
            return "shm";
        }
        if (typeName.find("UdsBackend") != std::string_view::npos) {
            return "uds";
        }
        if (typeName.find("SocketBackend") != std::string_view::npos) {
            return "socket";
        }
        if (typeName.find("FileBackend") != std::string_view::npos) {
            return "file";
        }
        if (typeName.find("InProcBackend") != std::string_view::npos) {
            return "inproc";
        }
        if (typeName.find("SimulationBackend") != std::string_view::npos) {
            return "sim";
        }
        if (typeName.find("VendorBackend") != std::string_view::npos) {
            return "vendor";
        }
        return "unknown";
    }

} // namespace

PerfBenchmarkHandler::PerfBenchmarkHandler(::Backend::IBackend& backend) noexcept
    : Core::Handler::IHandler(backend, Core::Handler::TopologySpec::sink())
{
}

bool PerfBenchmarkHandler::onConfigure(const Core::Config::Configuration& config)
{
    const auto intervalMs = config.getOr<std::uint64_t>("perf.interval_ms", 1000);
    if (intervalMs == 0) {
        PROXY_LOG_ERROR("PerfBenchmarkHandler: perf.interval_ms must be >= 1");
        return false;
    }

    m_reportIntervalMs = intervalMs;
    m_targetCount = config.getOr<std::uint64_t>("perf.target_count", 0);
    m_exitOnTarget = config.getOr<bool>("perf.exit_on_target", false);

    {
        std::lock_guard<std::mutex> lock(m_windowMutex);
        m_lastWindowReport = std::chrono::steady_clock::now();
        m_firstStep = true;
    }

    PROXY_LOG_INFO(
        "PerfBenchmarkHandler configured with end-to-end benchmark tracking (interval_ms={}, target_count={}, exit_on_target={})",
        m_reportIntervalMs,
        m_targetCount,
        m_exitOnTarget);

    return true;
}

Backend::MessageResult PerfBenchmarkHandler::onMessageReceived(
    std::string_view /*channelName*/,
    const Backend::MessageView& message)
{
    const std::uint64_t nowNs = Common::Compat::toEpochNs(Common::Compat::nowUtc());
    const std::uint64_t len = static_cast<std::uint64_t>(message.payload().size());
    const std::uint64_t ingressTs = message.timestampNs();

    std::uint64_t latNs = 0;
    std::uint64_t latSamples = 0;
    if (ingressTs > 0 && nowNs >= ingressTs) {
        latNs = nowNs - ingressTs;
        latSamples = 1;
    }

    recordBackingIfUnset(message);
    recordBatchMetrics(1, len, latNs, latSamples);
    return Backend::Consumed { };
}

void PerfBenchmarkHandler::onBatchReceived(
    std::string_view /*channelName*/,
    Common::Compat::span<const Backend::MessageView> messages,
    Common::Compat::span<Backend::MessageResult> outResults)
{
    const std::size_t count = std::min(messages.size(), outResults.size());
    if (count == 0) {
        return;
    }

    recordBackingIfUnset(messages[0]);

    const std::uint64_t nowNs = Common::Compat::toEpochNs(Common::Compat::nowUtc());

    std::uint64_t batchBytes = 0;
    std::uint64_t batchLatNs = 0;
    std::uint64_t batchLatSamples = 0;

    for (std::size_t i = 0; i < count; ++i) {
        const auto& msg = messages[i];
        batchBytes += static_cast<std::uint64_t>(msg.payload().size());

        const std::uint64_t ingressTs = msg.timestampNs();
        if (ingressTs > 0 && nowNs >= ingressTs) {
            batchLatNs += nowNs - ingressTs;
            ++batchLatSamples;
        }
        outResults[i] = Backend::Consumed { };
    }

    recordBatchMetrics(static_cast<std::uint64_t>(count), batchBytes, batchLatNs, batchLatSamples);
}

std::string_view PerfBenchmarkHandler::detectedBacking() const noexcept
{
    const char* label = m_backingLabel.load(std::memory_order_acquire);
    if (label != nullptr) {
        return label;
    }
    return deduceBackendName(const_cast<PerfBenchmarkHandler*>(this)->backend());
}

void PerfBenchmarkHandler::recordBackingIfUnset(const Backend::MessageView& message) noexcept
{
    if (m_backingLabel.load(std::memory_order_relaxed) != nullptr) {
        return;
    }

    std::string_view label;
    if (const auto lease = message.token()) {
        label = lease->describeBacking();
    }
    if (label.empty()) {
        label = deduceBackendName(backend());
    }

    const char* expected = nullptr;
    m_backingLabel.compare_exchange_strong(expected, label.data(), std::memory_order_release, std::memory_order_relaxed);
}

void PerfBenchmarkHandler::recordBatchMetrics(
    std::uint64_t count,
    std::uint64_t bytes,
    std::uint64_t latencySumNs,
    std::uint64_t latencySamples)
{
    std::call_once(m_startOnce, [this]() {
        m_benchmarkStart = std::chrono::steady_clock::now();
        m_hasStarted.store(true, std::memory_order_release);
    });

    const std::uint64_t prevTotal = m_totalReceived.fetch_add(count, std::memory_order_relaxed);
    m_msgCountWindow.fetch_add(count, std::memory_order_relaxed);

    if (bytes > 0) {
        m_bytesWindow.fetch_add(bytes, std::memory_order_relaxed);
        m_totalBytesCumulative.fetch_add(bytes, std::memory_order_relaxed);
    }

    if (latencySamples > 0) {
        m_latencySumNsWindow.fetch_add(latencySumNs, std::memory_order_relaxed);
        m_latencySamplesWindow.fetch_add(latencySamples, std::memory_order_relaxed);
        m_latencySumNsCumulative.fetch_add(latencySumNs, std::memory_order_relaxed);
        m_latencySamplesCumulative.fetch_add(latencySamples, std::memory_order_relaxed);
    }

    const std::uint64_t newTotal = prevTotal + count;
    if (m_targetCount > 0 && newTotal >= m_targetCount) {
        if (!m_summaryPrinted.exchange(true, std::memory_order_acq_rel)) {
            printFinalSummary();
            if (m_exitOnTarget) {
                std::raise(SIGINT);
            }
        }
    }
}

Core::Handler::StepAction PerfBenchmarkHandler::step()
{
    std::lock_guard<std::mutex> lock(m_windowMutex);
    const auto now = std::chrono::steady_clock::now();

    if (m_firstStep) {
        m_firstStep = false;
        m_lastWindowReport = now;
        return Core::Handler::RepeatEvery { std::chrono::milliseconds(m_reportIntervalMs) };
    }

    const auto elapsed = now - m_lastWindowReport;
    const double secs = std::chrono::duration<double>(elapsed).count();

    if (secs > 0.0) {
        const std::uint64_t count = m_msgCountWindow.exchange(0, std::memory_order_relaxed);
        const std::uint64_t bytes = m_bytesWindow.exchange(0, std::memory_order_relaxed);
        const std::uint64_t samples = m_latencySamplesWindow.exchange(0, std::memory_order_relaxed);
        const std::uint64_t latSum = m_latencySumNsWindow.exchange(0, std::memory_order_relaxed);

        const double throughput = static_cast<double>(count) / secs;
        const double bytesPerSec = static_cast<double>(bytes) / secs;
        const double avgMsgBytes = (count > 0) ? (static_cast<double>(bytes) / static_cast<double>(count)) : 0.0;
        const double avgLatNs = (samples > 0) ? (static_cast<double>(latSum) / static_cast<double>(samples)) : 0.0;

        PROXY_LOG_INFO(
            "[PERF SINK WINDOW TELEMETRY] backing={}, window_msgs={}, avg_msg_size={}, rate_mps={}, bandwidth={}, avg_latency={}",
            detectedBacking(),
            formatUint64Grouped(count),
            formatBytes(avgMsgBytes),
            formatDoubleGrouped(throughput, 1),
            formatBandwidth(bytesPerSec),
            formatDurationNs(avgLatNs));

        m_lastWindowReport = now;
    }

    return Core::Handler::RepeatEvery { std::chrono::milliseconds(m_reportIntervalMs) };
}

void PerfBenchmarkHandler::printFinalSummary()
{
    double totalTimeSecs = 1.0;
    if (m_hasStarted.load(std::memory_order_acquire)) {
        const auto elapsed = std::chrono::steady_clock::now() - m_benchmarkStart;
        totalTimeSecs = std::max(std::chrono::duration<double>(elapsed).count(), 1e-9);
    }

    const std::uint64_t totalMsgs = m_totalReceived.load(std::memory_order_relaxed);
    const std::uint64_t totalBytes = m_totalBytesCumulative.load(std::memory_order_relaxed);
    const std::uint64_t samples = m_latencySamplesCumulative.load(std::memory_order_relaxed);
    const std::uint64_t latSum = m_latencySumNsCumulative.load(std::memory_order_relaxed);

    const double overallRate = static_cast<double>(totalMsgs) / totalTimeSecs;
    const double overallBytesPerSec = static_cast<double>(totalBytes) / totalTimeSecs;
    const double avgMsgBytes = (totalMsgs > 0) ? (static_cast<double>(totalBytes) / static_cast<double>(totalMsgs)) : 0.0;
    const double overallAvgLatNs = (samples > 0) ? (static_cast<double>(latSum) / static_cast<double>(samples)) : 0.0;

    fmt::print(stderr,
        "\n=======================================================\n"
        "[DEFINITIVE BENCHMARK SUMMARY]\n"
        "Transport Backing:        {}\n"
        "Total Messages Processed: {}\n"
        "Total Data Transferred:   {}\n"
        "Avg Message Size:         {}\n"
        "Total Wall-Clock Time:    {}\n"
        "True Throughput:          {} msg/s\n"
        "True Bandwidth:           {}\n"
        "Overall Average Latency:  {}\n"
        "=======================================================\n\n",
        detectedBacking(),
        formatUint64Grouped(totalMsgs),
        formatBytes(static_cast<double>(totalBytes)),
        formatBytes(avgMsgBytes),
        formatDurationNs(totalTimeSecs * 1e9),
        formatDoubleGrouped(overallRate, 1),
        formatBandwidth(overallBytesPerSec),
        formatDurationNs(overallAvgLatNs));
}

std::string PerfBenchmarkHandler::formatUint64Grouped(std::uint64_t value)
{
    return groupDigitsWithApostrophe(std::to_string(value));
}

std::string PerfBenchmarkHandler::formatDoubleGrouped(double value, int decimals)
{
    const std::string formatted = fmt::format("{:.{}f}", value, decimals);
    const auto dotPos = formatted.find('.');
    if (dotPos == std::string::npos) {
        return formatted;
    }

    const std::string_view intPart(formatted.data(), dotPos);
    const std::string_view fracPart(formatted.data() + dotPos + 1, formatted.size() - dotPos - 1);

    std::string out;
    if (!intPart.empty() && intPart.front() == '-') {
        out.push_back('-');
        out.append(groupDigitsWithApostrophe(intPart.substr(1)));
    } else {
        out.append(groupDigitsWithApostrophe(intPart));
    }
    out.push_back('.');
    out.append(fracPart);
    return out;
}

std::string PerfBenchmarkHandler::formatBytes(double bytes)
{
    constexpr double kKiB = 1024.0;
    constexpr double kMiB = kKiB * 1024.0;
    constexpr double kGiB = kMiB * 1024.0;

    if (bytes >= kGiB) {
        return fmt::format("{} GiB", formatDoubleGrouped(bytes / kGiB, 2));
    }
    if (bytes >= kMiB) {
        return fmt::format("{} MiB", formatDoubleGrouped(bytes / kMiB, 2));
    }
    if (bytes >= kKiB) {
        return fmt::format("{} KiB", formatDoubleGrouped(bytes / kKiB, 2));
    }
    return fmt::format("{} B", formatUint64Grouped(static_cast<std::uint64_t>(std::llround(bytes))));
}

std::string PerfBenchmarkHandler::formatBandwidth(double bytesPerSec)
{
    return fmt::format("{}/s", formatBytes(bytesPerSec));
}

std::string PerfBenchmarkHandler::formatDurationNs(double ns)
{
    if (ns >= 1'000'000'000.0) {
        return fmt::format("{} s", formatDoubleGrouped(ns / 1'000'000'000.0, 2));
    }
    if (ns >= 1'000'000.0) {
        return fmt::format("{} ms", formatDoubleGrouped(ns / 1'000'000.0, 2));
    }
    if (ns >= 1'000.0) {
        return fmt::format("{} µs", formatDoubleGrouped(ns / 1'000.0, 2));
    }
    return fmt::format("{} ns", formatUint64Grouped(static_cast<std::uint64_t>(std::llround(ns))));
}

std::string_view deduceBackendName(const ::Backend::IBackend& backend) noexcept
{
    const std::string_view typeName = typeid(backend).name();
    if (typeName.find("ShmBackend") != std::string_view::npos) {
        return "shm";
    }
    if (typeName.find("UdsBackend") != std::string_view::npos) {
        return "uds";
    }
    if (typeName.find("SocketBackend") != std::string_view::npos) {
        return "socket";
    }
    if (typeName.find("FileBackend") != std::string_view::npos) {
        return "file";
    }
    if (typeName.find("InProcBackend") != std::string_view::npos) {
        return "inproc";
    }
    if (typeName.find("SimulationBackend") != std::string_view::npos) {
        return "sim";
    }
    if (typeName.find("VendorBackend") != std::string_view::npos) {
        return "vendor";
    }
    return "unknown";
}

} // namespace Proxy::Handler
