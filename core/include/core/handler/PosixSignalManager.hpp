#pragma once

#include <csignal>
#include <cstdint>
#include <functional>

namespace Core::Handler {

/**
 * @brief Thread-safe, event-driven manager for process-level POSIX signals (SIGINT / SIGTERM).
 *
 * Uses an async-signal-safe self-pipe and a single shared signal-watcher thread so multiple
 * `HandlerRunner` instances can subscribe concurrently without polling threads. Installs
 * `SIGINT`/`SIGTERM` handlers on the first active subscription and restores previous actions
 * automatically when the last subscription is released.
 */
class PosixSignalManager {
public:
    using ShutdownCallback = std::function<void()>;

    /**
     * @brief RAII subscription handle that unregisters its shutdown callback on destruction.
     */
    class Subscription {
    public:
        Subscription() noexcept = default;
        ~Subscription() noexcept;

        Subscription(Subscription&& other) noexcept;
        Subscription& operator=(Subscription&& other) noexcept;

        Subscription(const Subscription&) = delete;
        Subscription& operator=(const Subscription&) = delete;

        /**
         * @brief Unregisters this subscription if active. Safe to call multiple times.
         */
        void reset() noexcept;

        [[nodiscard]] explicit operator bool() const noexcept;

    private:
        friend class PosixSignalManager;
        explicit Subscription(std::uint64_t id) noexcept;

        std::uint64_t m_id { 0 };
    };

    /**
     * @brief Subscribes a callback to be invoked on a background thread when SIGINT or SIGTERM arrives.
     *
     * @param onShutdown Callback invoked upon signal delivery (e.g., `[this]() { stop(); }`).
     * @return RAII Subscription handle; destroying or resetting it unregisters the callback.
     * @throws std::system_error If self-pipe creation or sigaction registration fails.
     */
    [[nodiscard]] static Subscription subscribe(ShutdownCallback onShutdown);

    /**
     * @brief Checks if a process shutdown signal (SIGINT or SIGTERM) was received.
     */
    [[nodiscard]] static bool isShutdownRequested() noexcept;

    /**
     * @brief Clears the shutdown request flag.
     */
    static void reset() noexcept;

private:
    static void unsubscribe(std::uint64_t id) noexcept;
};

} // namespace Core::Handler
