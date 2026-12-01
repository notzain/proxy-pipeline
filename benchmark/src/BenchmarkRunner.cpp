#include "BenchmarkRunner.hpp"
#include <mutex>

namespace Proxy::Benchmark {

BenchmarkReceiver::BenchmarkReceiver(::Backend::IBackend& backend, std::size_t expectedCount)
    : Core::Handler::IHandler(backend)
    , m_expectedCount(expectedCount)
{
    m_latenciesUs.reserve(m_expectedCount);
}

Backend::MessageResult BenchmarkReceiver::onMessageReceived(std::string_view, const Backend::MessageView& message)
{
    const auto now = std::chrono::steady_clock::now();
    const auto nowNs = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count());
    const auto sentNs = message.timestampNs();
    const double latUs = (sentNs > 0 && nowNs >= sentNs)
        ? static_cast<double>(nowNs - sentNs) / 1000.0
        : 0.0;

    std::lock_guard lock(m_mutex);
    m_latenciesUs.push_back(latUs);
    m_lastReceiveTime = now;
    ++m_receivedCount;
    m_bytesReceived += message.payload().size();

    if (m_receivedCount >= m_expectedCount) {
        m_cv.notify_all();
    }
    return Backend::Consumed { };
}

void BenchmarkReceiver::onBatchReceived(
    std::string_view,
    Common::Compat::span<const Backend::MessageView> messages,
    Common::Compat::span<Backend::MessageResult> outResults)
{
    const auto now = std::chrono::steady_clock::now();
    const auto nowNs = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count());
    const auto count = std::min(messages.size(), outResults.size());
    std::size_t totalBytes = 0;

    std::lock_guard lock(m_mutex);
    for (std::size_t i = 0; i < count; ++i) {
        totalBytes += messages[i].payload().size();
        const auto sentNs = messages[i].timestampNs();
        const double latUs = (sentNs > 0 && nowNs >= sentNs)
            ? static_cast<double>(nowNs - sentNs) / 1000.0
            : 0.0;
        m_latenciesUs.push_back(latUs);
        outResults[i] = Backend::Consumed { };
    }
    m_lastReceiveTime = now;
    m_receivedCount += count;
    m_bytesReceived += totalBytes;

    if (m_receivedCount >= m_expectedCount) {
        m_cv.notify_all();
    }
}

bool BenchmarkReceiver::waitForCompletion(std::chrono::milliseconds timeout, std::chrono::milliseconds idleDrainTimeout)
{
    std::unique_lock lock(m_mutex);
    auto startTime = std::chrono::steady_clock::now();

    while (m_receivedCount < m_expectedCount) {
        std::size_t countBefore = m_receivedCount;
        auto waitSlice = (countBefore > 0) ? idleDrainTimeout : std::chrono::milliseconds(50);
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - startTime);

        if (elapsed >= timeout) {
            break;
        }

        m_cv.wait_for(lock, waitSlice);

        if (m_receivedCount >= m_expectedCount) {
            return true;
        }

        // If packets have already started arriving and no new packet arrived during idleDrainTimeout, stream has drained
        if (countBefore > 0 && m_receivedCount == countBefore) {
            break;
        }
    }
    return m_receivedCount >= m_expectedCount;
}

const std::vector<double>& BenchmarkReceiver::getLatenciesUs() const noexcept
{
    return m_latenciesUs;
}

std::chrono::steady_clock::time_point BenchmarkReceiver::getLastReceiveTime() const noexcept
{
    return m_lastReceiveTime;
}

std::size_t BenchmarkReceiver::getReceivedCount() const noexcept
{
    return m_receivedCount;
}

std::size_t BenchmarkReceiver::getBytesReceived() const noexcept
{
    return m_bytesReceived;
}

} // namespace Proxy::Benchmark
