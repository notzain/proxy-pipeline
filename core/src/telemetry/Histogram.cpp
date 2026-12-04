#include "core/telemetry/Histogram.hpp"
#include "common/compat/BitCast.hpp"
#include "common/memory/SmallSpanBuffer.hpp"
#include <algorithm>
#include <cmath>

namespace Core::Telemetry {

namespace {

    inline void atomicAddDouble(std::atomic<uint64_t>& atomicBits, double delta) noexcept
    {
        uint64_t currentBits = atomicBits.load(std::memory_order_relaxed);
        while (true) {
            double currentVal = Common::Compat::bit_cast<double>(currentBits);
            double newVal = currentVal + delta;
            uint64_t newBits = Common::Compat::bit_cast<uint64_t>(newVal);
            if (atomicBits.compare_exchange_weak(currentBits, newBits, std::memory_order_relaxed, std::memory_order_relaxed)) {
                break;
            }
        }
    }

    constexpr double DefaultLatencyBounds[] = {
        1.0, 5.0, 10.0, 25.0, 50.0, 100.0, 250.0, 500.0,
        1000.0, 2500.0, 5000.0, 10000.0, 25000.0, 50000.0, 100000.0
    };

} // namespace

Histogram::Histogram() = default;

Histogram::Histogram(std::string name, std::string help, Common::Compat::span<const double> bucketBounds)
    : m_name(std::move(name))
    , m_help(std::move(help))
    , m_bounds(bucketBounds.begin(), bucketBounds.end())
{
    std::sort(m_bounds.begin(), m_bounds.end());
    m_buckets.reserve(m_bounds.size());
    for (double bound : m_bounds) {
        m_buckets.emplace_back(bound);
    }
}

Histogram Histogram::defaultLatency(std::string name, std::string help)
{
    return Histogram(std::move(name), std::move(help), DefaultLatencyBounds);
}

Histogram::~Histogram() = default;

Histogram::Histogram(Histogram&& other) noexcept
    : m_name(std::move(other.m_name))
    , m_help(std::move(other.m_help))
    , m_bounds(std::move(other.m_bounds))
    , m_buckets(std::move(other.m_buckets))
    , m_count(other.m_count.load(std::memory_order_relaxed))
    , m_sumRawBits(other.m_sumRawBits.load(std::memory_order_relaxed))
{
}

Histogram& Histogram::operator=(Histogram&& other) noexcept
{
    if (this != &other) {
        m_name = std::move(other.m_name);
        m_help = std::move(other.m_help);
        m_bounds = std::move(other.m_bounds);
        m_buckets = std::move(other.m_buckets);
        m_count.store(other.m_count.load(std::memory_order_relaxed), std::memory_order_relaxed);
        m_sumRawBits.store(other.m_sumRawBits.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }
    return *this;
}

void Histogram::observe(double value) noexcept
{
    m_count.fetch_add(1, std::memory_order_relaxed);
    atomicAddDouble(m_sumRawBits, value);

    // Increment only the first bucket whose upper bound >= value (O(log N) search + 1 atomic op);
    // cumulative counts are computed on read inside snapshot().
    const auto it = std::lower_bound(m_bounds.begin(), m_bounds.end(), value);
    if (it != m_bounds.end()) {
        const auto idx = static_cast<std::size_t>(std::distance(m_bounds.begin(), it));
        m_buckets[idx].count.fetch_add(1, std::memory_order_relaxed);
    }
}

void Histogram::observeBatch(Common::Compat::span<const double> values) noexcept
{
    if (values.empty()) {
        return;
    }

    const std::size_t bucketCount = m_bounds.size();
    Common::Memory::SmallSpanBuffer<uint64_t, 32> bucketDeltas(bucketCount);
    for (std::size_t i = 0; i < bucketCount; ++i) {
        bucketDeltas[i] = 0;
    }

    double batchSum = 0.0;
    for (double value : values) {
        batchSum += value;
        const auto it = std::lower_bound(m_bounds.begin(), m_bounds.end(), value);
        if (it != m_bounds.end()) {
            const auto idx = static_cast<std::size_t>(std::distance(m_bounds.begin(), it));
            ++bucketDeltas[idx];
        }
    }

    m_count.fetch_add(static_cast<uint64_t>(values.size()), std::memory_order_relaxed);
    atomicAddDouble(m_sumRawBits, batchSum);
    for (std::size_t i = 0; i < bucketCount; ++i) {
        if (bucketDeltas[i] > 0) {
            m_buckets[i].count.fetch_add(bucketDeltas[i], std::memory_order_relaxed);
        }
    }
}

void Histogram::reset() noexcept
{
    m_count.store(0, std::memory_order_relaxed);
    m_sumRawBits.store(0, std::memory_order_relaxed);
    for (auto& bucket : m_buckets) {
        bucket.count.store(0, std::memory_order_relaxed);
    }
}

double Histogram::sum() const noexcept
{
    uint64_t bits = m_sumRawBits.load(std::memory_order_relaxed);
    return Common::Compat::bit_cast<double>(bits);
}

uint64_t Histogram::count() const noexcept
{
    return m_count.load(std::memory_order_relaxed);
}

const std::string& Histogram::name() const noexcept
{
    return m_name;
}

const std::string& Histogram::help() const noexcept
{
    return m_help;
}

Histogram::Snapshot Histogram::snapshot() const
{
    Snapshot snap;
    snap.count = m_count.load(std::memory_order_relaxed);
    snap.sum = sum();
    snap.buckets.reserve(m_buckets.size());

    uint64_t cumulative = 0;
    for (const auto& b : m_buckets) {
        cumulative += b.count.load(std::memory_order_relaxed);
        snap.buckets.emplace_back(b.upperBond, cumulative);
    }
    return snap;
}

} // namespace Core::Telemetry
