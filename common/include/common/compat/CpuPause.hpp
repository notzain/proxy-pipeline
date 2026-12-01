#pragma once

#include <chrono>
#include <cstdint>
#include <thread>

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#include <immintrin.h>
#endif

namespace Common::Compat {

/**
 * @brief Emits a hardware spin-wait hint (PAUSE on x86, YIELD on ARM64) to reduce
 *        power consumption and memory-order pipeline stalls inside tight spin loops.
 */
inline void cpuPause() noexcept
{
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
    _mm_pause();
#elif defined(__aarch64__) || defined(_M_ARM64)
    asm volatile("yield" ::: "memory");
#else
    std::this_thread::yield();
#endif
}

/**
 * @brief Simple three-stage adaptive backoff for short lock-free contention loops:
 *        hardware pause -> OS thread yield -> short sleep.
 */
class SpinBackoff {
public:
    constexpr explicit SpinBackoff(
        std::uint32_t pauseIterations = 64,
        std::uint32_t yieldIterations = 16,
        std::chrono::microseconds sleepStep = std::chrono::microseconds(50)) noexcept
        : m_pauseLimit(pauseIterations)
        , m_yieldLimit(pauseIterations + yieldIterations)
        , m_sleepStep(sleepStep)
    {
    }

    /**
     * @brief Advances one backoff step. Returns true if still in the spin/yield phase,
     *        or false once the caller should fall back to kernel blocking/sleeping.
     */
    bool spinOnce() noexcept
    {
        if (m_step < m_pauseLimit) {
            cpuPause();
            ++m_step;
            return true;
        }
        if (m_step < m_yieldLimit) {
            std::this_thread::yield();
            ++m_step;
            return true;
        }
        return false;
    }

    /**
     * @brief Advances one backoff step, sleeping `sleepStep` once spin/yield are exhausted.
     */
    void waitOnce() noexcept
    {
        if (!spinOnce()) {
            std::this_thread::sleep_for(m_sleepStep);
        }
    }

    void reset() noexcept
    {
        m_step = 0;
    }

private:
    std::uint32_t m_pauseLimit;
    std::uint32_t m_yieldLimit;
    std::chrono::microseconds m_sleepStep;
    std::uint32_t m_step { 0 };
};

} // namespace Common::Compat
