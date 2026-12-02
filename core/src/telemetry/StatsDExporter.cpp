#include "core/telemetry/StatsDExporter.hpp"
#include "common/compat/StringView.hpp"
#include "common/net/SocketAddress.hpp"
#include "common/net/SocketOps.hpp"
#include "log/Log.hpp"
#include <charconv>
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

std::uint64_t StatsDExporter::computeCounterDelta(std::string_view metricKey, std::string_view rawValue)
{
    std::uint64_t current = 0;
    auto [ptr, ec] = std::from_chars(rawValue.data(), rawValue.data() + rawValue.size(), current);
    if (ec != std::errc() || ptr != rawValue.data() + rawValue.size()) {
        return 0;
    }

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

    // Convert Prometheus text representation into StatsD format lines
    // or serialize directly from registry
    std::string prom = m_registry.toPrometheus();
    if (prom.empty()) {
        return;
    }

    // Parse Prometheus format line-by-line and send StatsD metrics
    std::string_view remaining = prom;
    std::string currentType = "g";

    while (!remaining.empty()) {
        auto newlinePos = remaining.find('\n');
        std::string_view line = (newlinePos == std::string_view::npos) ? remaining : remaining.substr(0, newlinePos);
        remaining = (newlinePos == std::string_view::npos) ? std::string_view { } : remaining.substr(newlinePos + 1);

        if (line.empty()) {
            continue;
        }

        if (Common::Compat::starts_with(line, "# TYPE ")) {
            auto space1 = line.find(' ', 7);
            if (space1 != std::string_view::npos) {
                std::string_view type = line.substr(space1 + 1);
                if (type == "counter") {
                    currentType = "c";
                } else if (type == "gauge") {
                    currentType = "g";
                } else if (type == "histogram") {
                    currentType = "ms";
                } else {
                    currentType = "g";
                }
            }
            continue;
        }

        if (Common::Compat::starts_with(line, '#')) {
            continue;
        }

        auto spacePos = line.find(' ');
        if (spacePos == std::string_view::npos) {
            continue;
        }

        std::string_view key = line.substr(0, spacePos);
        std::string_view val = line.substr(spacePos + 1);

        // Filter bucket lines or convert:
        if (Common::Compat::ends_with(key, "_sum")) {
            auto base = key.substr(0, key.size() - 4);
            sendRaw(fmt::format("{}.{}.sum:{}|ms\n", m_prefix, base, val));
        } else if (Common::Compat::ends_with(key, "_count")) {
            auto base = key.substr(0, key.size() - 6);
            const std::uint64_t delta = computeCounterDelta(key, val);
            if (delta > 0) {
                sendRaw(fmt::format("{}.{}.count:{}|c\n", m_prefix, base, delta));
            }
        } else if (auto bucketPos = key.find("_bucket{le=\""); bucketPos != std::string_view::npos) {
            auto base = key.substr(0, bucketPos);
            auto leStart = bucketPos + 12;
            auto leEnd = key.find('"', leStart);
            if (leEnd != std::string_view::npos) {
                auto le = key.substr(leStart, leEnd - leStart);
                sendRaw(fmt::format("{}.{}.bucket.{}:{}|g\n", m_prefix, base, le, val));
            }
        } else if (key.find('{') == std::string_view::npos) {
            if (currentType == "c") {
                const std::uint64_t delta = computeCounterDelta(key, val);
                if (delta > 0) {
                    sendRaw(fmt::format("{}.{}:{}|c\n", m_prefix, key, delta));
                }
            } else {
                sendRaw(fmt::format("{}.{}:{}|{}\n", m_prefix, key, val, currentType));
            }
        }
    }
}

} // namespace Core::Telemetry
