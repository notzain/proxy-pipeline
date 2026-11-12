#pragma once

#include <atomic>
#include <cstddef>

namespace Common::Net {

inline constexpr double DefaultHighWatermarkRatio = 0.80;
inline constexpr double DefaultLowWatermarkRatio = 0.50;

/**
 * @brief Thread-safe dual-threshold hysteresis flow controller.
 *
 * Tracks queue or buffer depth against high and low watermarks to prevent
 * chattering/rapid oscillation between paused and resumed states.
 */
class FlowController {
public:
    /**
     * @brief Constructs a FlowController with specified capacity and watermark ratios.
     *
     * @param totalCapacity Maximum capacity of the supervised queue or buffer.
     * @param highWatermarkRatio Fraction of capacity (0.0 to 1.0) at which backpressure triggers.
     * @param lowWatermarkRatio Fraction of capacity (0.0 to 1.0) at which backpressure clears.
     */
    explicit FlowController(
        std::size_t totalCapacity,
        double highWatermarkRatio = DefaultHighWatermarkRatio,
        double lowWatermarkRatio = DefaultLowWatermarkRatio) noexcept;

    /**
     * @brief Evaluates the current depth and updates the backpressure throttling state.
     *
     * @param currentDepth Current number of occupied slots or elements.
     * @return true if currently throttled/high-watermark reached, false if flowing normally.
     */
    bool update(std::size_t currentDepth) noexcept;

    /**
     * @brief Returns true if backpressure is actively asserted.
     */
    [[nodiscard]] bool isThrottled() const noexcept;

    [[nodiscard]] std::size_t capacity() const noexcept;
    [[nodiscard]] std::size_t highWatermark() const noexcept;
    [[nodiscard]] std::size_t lowWatermark() const noexcept;

    [[nodiscard]] double occupancyRatio(std::size_t currentDepth) const noexcept;

private:
    std::size_t m_capacity;
    std::size_t m_highWatermark;
    std::size_t m_lowWatermark;
    std::atomic<bool> m_isThrottled { false };
};

} // namespace Common::Net
