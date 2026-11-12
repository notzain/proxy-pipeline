#include "common/net/FlowController.hpp"

namespace Common::Net {

FlowController::FlowController(
    std::size_t totalCapacity,
    double highWatermarkRatio,
    double lowWatermarkRatio) noexcept
    : m_capacity(totalCapacity)
    , m_highWatermark(static_cast<std::size_t>(totalCapacity * highWatermarkRatio))
    , m_lowWatermark(static_cast<std::size_t>(totalCapacity * lowWatermarkRatio))
{
    if (m_highWatermark > m_capacity) {
        m_highWatermark = m_capacity;
    }
    if (m_lowWatermark >= m_highWatermark) {
        m_lowWatermark = m_highWatermark > 0 ? m_highWatermark / 2 : 0;
    }
}

bool FlowController::update(std::size_t currentDepth) noexcept
{
    if (currentDepth >= m_highWatermark) {
        m_isThrottled.store(true, std::memory_order_release);
        return true;
    }
    if (m_isThrottled.load(std::memory_order_relaxed) && currentDepth <= m_lowWatermark) {
        m_isThrottled.store(false, std::memory_order_release);
        return false;
    }
    return m_isThrottled.load(std::memory_order_acquire);
}

bool FlowController::isThrottled() const noexcept
{
    return m_isThrottled.load(std::memory_order_acquire);
}

std::size_t FlowController::capacity() const noexcept
{
    return m_capacity;
}

std::size_t FlowController::highWatermark() const noexcept
{
    return m_highWatermark;
}

std::size_t FlowController::lowWatermark() const noexcept
{
    return m_lowWatermark;
}

double FlowController::occupancyRatio(std::size_t currentDepth) const noexcept
{
    return m_capacity > 0 ? static_cast<double>(currentDepth) / static_cast<double>(m_capacity) : 0.0;
}

} // namespace Common::Net
