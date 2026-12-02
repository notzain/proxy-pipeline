#include "core/telemetry/StatsDExporter.hpp"
#include "common/net/SocketAddress.hpp"
#include "common/net/SocketOps.hpp"
#include "core/telemetry/IMetricVisitor.hpp"
#include "log/Log.hpp"
#include <cstring>
#include <fmt/core.h>
#include <sys/socket.h>
#include <unistd.h>

namespace Core::Telemetry {

StatsDExporter::StatsDExporter(
    std::string host,
    uint16_t port,
    std::string prefix,
    MetricsRegistry& registry)
    : m_host(std::move(host))
    , m_port(port)
    , m_prefix(std::move(prefix))
    , m_registry(registry)
{
    initSocket();
}

StatsDExporter::~StatsDExporter()
{
    stop();
}

void StatsDExporter::initSocket()
{
    m_socketFd.reset(::socket(AF_INET, SOCK_DGRAM, 0));
    if (!m_socketFd) {
        PROXY_LOG_ERROR("Failed to create UDP socket: {errorMessage}", std::strerror(errno));
        return;
    }

    const auto destAddr = Common::Net::SocketAddress::fromString(m_host, m_port);
    if (destAddr.family() == Common::Net::AddressFamily::Unknown) {
        PROXY_LOG_ERROR("Invalid host address '{host}'", m_host);
        m_socketFd.reset();
        return;
    }

    if (!Common::Net::connect(m_socketFd.get(), destAddr)) {
        PROXY_LOG_ERROR("Failed to connect UDP socket to {host}:{port}: {errorMessage}", m_host, m_port, std::strerror(errno));
        m_socketFd.reset();
    }
}

void StatsDExporter::start(std::chrono::milliseconds interval)
{
    if (m_running.exchange(true)) {
        return;
    }

    m_worker = std::thread([this, interval]() {
        std::unique_lock<std::mutex> lock(m_stopMutex);
        while (m_running.load(std::memory_order_relaxed)) {
            if (m_stopCv.wait_for(lock, interval, [this]() {
                    return !m_running.load(std::memory_order_relaxed);
                })) {
                break;
            }
            lock.unlock();
            flushNow();
            lock.lock();
        }
    });
}

void StatsDExporter::stop()
{
    {
        std::lock_guard<std::mutex> lock(m_stopMutex);
        if (!m_running.exchange(false)) {
            return;
        }
    }
    m_stopCv.notify_all();
    if (m_worker.joinable()) {
        m_worker.join();
    }
}

void StatsDExporter::sendRaw(std::string_view payload)
{
    if (!m_socketFd || payload.empty()) {
        return;
    }
    ::send(m_socketFd.get(), payload.data(), payload.size(), 0);
}

void StatsDExporter::sendCount(std::string_view metric, int64_t count)
{
    std::string msg;
    if (!m_prefix.empty()) {
        msg = fmt::format("{}.{}:{}|c\n", m_prefix, metric, count);
    } else {
        msg = fmt::format("{}:{}|c\n", metric, count);
    }
    sendRaw(msg);
}

void StatsDExporter::sendGauge(std::string_view metric, int64_t value)
{
    std::string msg;
    if (!m_prefix.empty()) {
        msg = fmt::format("{}.{}:{}|g\n", m_prefix, metric, value);
    } else {
        msg = fmt::format("{}:{}|g\n", metric, value);
    }
    sendRaw(msg);
}

void StatsDExporter::sendTiming(std::string_view metric, double milliseconds)
{
    std::string msg;
    if (!m_prefix.empty()) {
        msg = fmt::format("{}.{}:{:.3f}|ms\n", m_prefix, metric, milliseconds);
    } else {
        msg = fmt::format("{}:{:.3f}|ms\n", metric, milliseconds);
    }
    sendRaw(msg);
}

std::uint64_t StatsDExporter::computeCounterDelta(std::string_view metricKey, std::uint64_t current)
{
    std::string key(metricKey);
    auto it = m_lastCounterValues.find(key);
    if (it == m_lastCounterValues.end()) {
        m_lastCounterValues.emplace(std::move(key), current);
        return current;
    }

    const std::uint64_t prev = it->second;
    it->second = current;
    return (current >= prev) ? (current - prev) : current;
}

void StatsDExporter::flushNow()
{
    if (!m_socketFd) {
        return;
    }

    std::lock_guard<std::mutex> flushLock(m_flushMutex);

    struct BatchingVisitor final : IMetricVisitor {
        StatsDExporter& exporter;
        std::string datagram;

        explicit BatchingVisitor(StatsDExporter& exp)
            : exporter(exp)
        {
            datagram.reserve(MaxDatagramBytes);
        }

        void appendLine(std::string_view line)
        {
            if (line.empty()) {
                return;
            }
            if (!datagram.empty() && datagram.size() + line.size() > MaxDatagramBytes) {
                exporter.sendRaw(datagram);
                datagram.clear();
            }
            if (line.size() > MaxDatagramBytes) {
                exporter.sendRaw(line);
                return;
            }
            datagram.append(line);
        }

        void flushRemaining()
        {
            if (!datagram.empty()) {
                exporter.sendRaw(datagram);
                datagram.clear();
            }
        }

        void visitCounter(const Counter& counter) override
        {
            const std::uint64_t delta = exporter.computeCounterDelta(counter.name(), counter.value());
            if (delta == 0) {
                return;
            }
            if (!exporter.m_prefix.empty()) {
                appendLine(fmt::format("{}.{}:{}|c\n", exporter.m_prefix, counter.name(), delta));
            } else {
                appendLine(fmt::format("{}:{}|c\n", counter.name(), delta));
            }
        }

        void visitGauge(const Gauge& gauge) override
        {
            if (!exporter.m_prefix.empty()) {
                appendLine(fmt::format("{}.{}:{}|g\n", exporter.m_prefix, gauge.name(), gauge.value()));
            } else {
                appendLine(fmt::format("{}:{}|g\n", gauge.name(), gauge.value()));
            }
        }

        void visitHistogram(const Histogram& histogram) override
        {
            const auto snap = histogram.snapshot();
            const auto& name = histogram.name();
            const std::string countKey = fmt::format("{}_count", name);
            const std::uint64_t countDelta = exporter.computeCounterDelta(countKey, snap.count);

            for (const auto& [le, bucketCount] : snap.buckets) {
                if (!exporter.m_prefix.empty()) {
                    appendLine(fmt::format("{}.{}.bucket.{:.3f}:{}|g\n", exporter.m_prefix, name, le, bucketCount));
                } else {
                    appendLine(fmt::format("{}.bucket.{:.3f}:{}|g\n", name, le, bucketCount));
                }
            }
            if (!exporter.m_prefix.empty()) {
                appendLine(fmt::format("{}.{}.bucket.+Inf:{}|g\n", exporter.m_prefix, name, snap.count));
                appendLine(fmt::format("{}.{}.sum:{:.6f}|ms\n", exporter.m_prefix, name, snap.sum));
                if (countDelta > 0) {
                    appendLine(fmt::format("{}.{}.count:{}|c\n", exporter.m_prefix, name, countDelta));
                }
            } else {
                appendLine(fmt::format("{}.bucket.+Inf:{}|g\n", name, snap.count));
                appendLine(fmt::format("{}.sum:{:.6f}|ms\n", name, snap.sum));
                if (countDelta > 0) {
                    appendLine(fmt::format("{}.count:{}|c\n", name, countDelta));
                }
            }
        }
    };

    BatchingVisitor visitor(*this);
    m_registry.visit(visitor);
    visitor.flushRemaining();
}

} // namespace Core::Telemetry
