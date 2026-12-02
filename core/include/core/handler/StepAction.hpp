#pragma once

#include "common/types/Variant.hpp"
#include <chrono>

namespace Core::Handler {

/**
 * @brief Invoke `step()` again immediately without sleeping.
 */
struct RepeatNow { };

/**
 * @brief Wait `delay` after `step()` returns before invoking `step()` again (fixed delay).
 */
struct RepeatAfter {
    std::chrono::nanoseconds delay { 0 };

    constexpr RepeatAfter() noexcept = default;

    template <typename Rep, typename Period>
    constexpr explicit RepeatAfter(std::chrono::duration<Rep, Period> d) noexcept
        : delay(std::chrono::duration_cast<std::chrono::nanoseconds>(d))
    {
    }
};

/**
 * @brief Maintain a fixed cadence relative to when `step()` started (fixed rate).
 *
 * If `step()` took longer than `interval`, the next invocation runs immediately.
 */
struct RepeatEvery {
    std::chrono::nanoseconds interval { 0 };

    constexpr RepeatEvery() noexcept = default;

    template <typename Rep, typename Period>
    constexpr explicit RepeatEvery(std::chrono::duration<Rep, Period> d) noexcept
        : interval(std::chrono::duration_cast<std::chrono::nanoseconds>(d))
    {
    }
};

/**
 * @brief Stop invoking `step()` for this handler while keeping the handler alive for input channels.
 */
struct RepeatNever { };

/**
 * @brief Scheduling directive returned by `IHandler::step()`.
 *
 * Allows each handler to tell its execution strategy when `step()` should next run,
 * eliminating hardcoded polling sleeps and per-handler timer bookkeeping.
 */
using StepAction = Common::Types::Variant<RepeatNow, RepeatAfter, RepeatEvery, RepeatNever>;

} // namespace Core::Handler
