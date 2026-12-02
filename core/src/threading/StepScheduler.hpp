#pragma once

#include "common/compat/StopToken.hpp"
#include "core/handler/StepAction.hpp"
#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>

namespace Core::Handler {
class IHandler;
}

namespace Core::Threading {

/**
 * @brief Drives `IHandler::step()` scheduling and interruptible waits for execution strategies.
 *
 * Translates `Handler::StepAction` directives into next-run deadlines and performs
 * `stop_token`-interruptible sleeps so long intervals (`RepeatAfter`, `RepeatEvery`)
 * still shut down immediately on `stop()` / `SIGINT`.
 */
class StepScheduler {
public:
    using Clock = std::chrono::steady_clock;

    /**
     * @brief Computes the next scheduled deadline for `step()`, or `std::nullopt` for `RepeatNever`.
     *
     * @param action Directive returned by the most recent `step()` call.
     * @param stepStart Monotonic timestamp immediately before `step()` ran.
     * @param stepEnd Monotonic timestamp immediately after `step()` returned.
     */
    [[nodiscard]] static std::optional<Clock::time_point> computeNextDeadline(
        const Handler::StepAction& action,
        Clock::time_point stepStart,
        Clock::time_point stepEnd) noexcept;

    /**
     * @brief Sleeps until `deadline`, waking immediately if `stoken` stops or `running` becomes false.
     */
    static void waitUntil(
        Clock::time_point deadline,
        const Common::Compat::stop_token& stoken,
        const std::atomic<bool>& running);

    /**
     * @brief Sleeps indefinitely until `stoken` stops or `running` becomes false.
     */
    static void waitForStop(
        const Common::Compat::stop_token& stoken,
        const std::atomic<bool>& running);

    /**
     * @brief Runs a dedicated `step()` loop until `RepeatNever`, `stoken`, or `running` stops it.
     *
     * @param handler Handler whose `step()` method is invoked.
     * @param stoken Stop token that interrupts waits and terminates the loop.
     * @param running Strategy running flag.
     * @param serializeMutex Optional mutex locked around `handler.step()` when handler access is serialized.
     */
    static void runLoop(
        Handler::IHandler& handler,
        const Common::Compat::stop_token& stoken,
        const std::atomic<bool>& running,
        std::mutex* serializeMutex = nullptr);
};

} // namespace Core::Threading
