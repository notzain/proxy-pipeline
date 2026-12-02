#include "StepScheduler.hpp"
#include "core/handler/IHandler.hpp"
#include <condition_variable>

namespace Core::Threading {

std::optional<StepScheduler::Clock::time_point> StepScheduler::computeNextDeadline(
    const Handler::StepAction& action,
    Clock::time_point stepStart,
    Clock::time_point stepEnd) noexcept
{
    return action.match(
        [&](const Handler::RepeatNow&) -> std::optional<Clock::time_point> {
            return stepEnd;
        },
        [&](const Handler::RepeatAfter& after) -> std::optional<Clock::time_point> {
            if (after.delay <= std::chrono::nanoseconds::zero()) {
                return stepEnd;
            }
            return stepEnd + after.delay;
        },
        [&](const Handler::RepeatEvery& every) -> std::optional<Clock::time_point> {
            if (every.interval <= std::chrono::nanoseconds::zero()) {
                return stepEnd;
            }
            const auto target = stepStart + every.interval;
            return target > stepEnd ? target : stepEnd;
        },
        [&](const Handler::RepeatNever&) -> std::optional<Clock::time_point> {
            return std::nullopt;
        });
}

void StepScheduler::waitUntil(
    Clock::time_point deadline,
    const Common::Compat::stop_token& stoken,
    const std::atomic<bool>& running)
{
    if (stoken.stop_requested() || !running.load(std::memory_order_acquire)) {
        return;
    }
    if (deadline <= Clock::now()) {
        return;
    }

    std::mutex mutex;
    std::condition_variable cv;
    Common::Compat::stop_callback onStop(stoken, [&]() {
        {
            std::lock_guard lock(mutex);
        }
        cv.notify_all();
    });

    std::unique_lock lock(mutex);
    cv.wait_until(lock, deadline, [&]() {
        return stoken.stop_requested() || !running.load(std::memory_order_acquire);
    });
}

void StepScheduler::waitForStop(
    const Common::Compat::stop_token& stoken,
    const std::atomic<bool>& running)
{
    if (stoken.stop_requested() || !running.load(std::memory_order_acquire)) {
        return;
    }

    std::mutex mutex;
    std::condition_variable cv;
    Common::Compat::stop_callback onStop(stoken, [&]() {
        {
            std::lock_guard lock(mutex);
        }
        cv.notify_all();
    });

    std::unique_lock lock(mutex);
    cv.wait(lock, [&]() {
        return stoken.stop_requested() || !running.load(std::memory_order_acquire);
    });
}

void StepScheduler::runLoop(
    Handler::IHandler& handler,
    const Common::Compat::stop_token& stoken,
    const std::atomic<bool>& running,
    std::mutex* serializeMutex)
{
    while (!stoken.stop_requested() && running.load(std::memory_order_acquire)) {
        const auto stepStart = Clock::now();
        Handler::StepAction action = Handler::RepeatNever { };
        if (serializeMutex != nullptr) {
            std::lock_guard lock(*serializeMutex);
            action = handler.step();
        } else {
            action = handler.step();
        }
        const auto stepEnd = Clock::now();

        const auto nextDeadline = computeNextDeadline(action, stepStart, stepEnd);
        if (!nextDeadline.has_value()) {
            return;
        }
        waitUntil(*nextDeadline, stoken, running);
    }
}

} // namespace Core::Threading
