#include "core/handler/PosixSignalManager.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace Core::Handler {

namespace {

    static_assert(std::atomic<bool>::is_always_lock_free);
    static_assert(std::atomic<int>::is_always_lock_free);

    constexpr char kSignalByte = 'S';
    constexpr char kQuitByte = 'Q';

    struct SubscriberEntry {
        std::uint64_t id { 0 };
        PosixSignalManager::ShutdownCallback callback;
    };

    std::atomic<bool> g_shutdownRequested { false };
    std::atomic<int> g_signalWriteFd { -1 };

    std::mutex g_lifecycleMutex;
    std::mutex g_callbacksMutex;
    std::uint64_t g_nextSubscriberId { 1 };
    std::vector<SubscriberEntry> g_subscribers;

    int g_pipeFd[2] { -1, -1 };
    std::thread g_watcherThread;
    struct sigaction g_previousSigintAction { };
    struct sigaction g_previousSigtermAction { };
    bool g_handlersInstalled { false };

    extern "C" void proxySignalHandler(int signal)
    {
        if (signal == SIGINT || signal == SIGTERM) {
            g_shutdownRequested.store(true, std::memory_order_relaxed);
            const int writeFd = g_signalWriteFd.load(std::memory_order_acquire);
            if (writeFd >= 0) {
                const char byte = kSignalByte;
                const ssize_t written = ::write(writeFd, &byte, 1);
                (void)written;
            }
        }
    }

    void closePipeLocked() noexcept
    {
        g_signalWriteFd.store(-1, std::memory_order_release);
        if (g_pipeFd[0] >= 0) {
            ::close(g_pipeFd[0]);
            g_pipeFd[0] = -1;
        }
        if (g_pipeFd[1] >= 0) {
            ::close(g_pipeFd[1]);
            g_pipeFd[1] = -1;
        }
    }

    void watcherLoop(int readFd)
    {
        while (true) {
            char byte = 0;
            const ssize_t n = ::read(readFd, &byte, 1);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            if (n == 0 || byte == kQuitByte) {
                break;
            }
            if (byte == kSignalByte) {
                std::vector<PosixSignalManager::ShutdownCallback> callbacks;
                {
                    std::lock_guard lock(g_callbacksMutex);
                    callbacks.reserve(g_subscribers.size());
                    for (const auto& entry : g_subscribers) {
                        if (entry.callback) {
                            callbacks.push_back(entry.callback);
                        }
                    }
                }
                for (auto& cb : callbacks) {
                    try {
                        cb();
                    } catch (...) {
                    }
                }
            }
        }
    }

    void installHandlersLocked()
    {
        if (g_handlersInstalled) {
            return;
        }

        if (::pipe(g_pipeFd) != 0) {
            throw std::system_error(errno, std::generic_category(), "Failed to create signal self-pipe");
        }

        for (int fd : g_pipeFd) {
            const int fdFlags = ::fcntl(fd, F_GETFD, 0);
            if (fdFlags >= 0) {
                (void)::fcntl(fd, F_SETFD, fdFlags | FD_CLOEXEC);
            }
        }
        const int writeFlags = ::fcntl(g_pipeFd[1], F_GETFL, 0);
        if (writeFlags >= 0) {
            (void)::fcntl(g_pipeFd[1], F_SETFL, writeFlags | O_NONBLOCK);
        }

        g_shutdownRequested.store(false, std::memory_order_relaxed);
        g_signalWriteFd.store(g_pipeFd[1], std::memory_order_release);

        struct sigaction action { };
        action.sa_handler = proxySignalHandler;
        sigemptyset(&action.sa_mask);
        action.sa_flags = 0;

        if (sigaction(SIGINT, &action, &g_previousSigintAction) != 0) {
            const int error = errno;
            closePipeLocked();
            throw std::system_error(error, std::generic_category(), "Failed to register SIGINT handler");
        }

        if (sigaction(SIGTERM, &action, &g_previousSigtermAction) != 0) {
            const int error = errno;
            if (sigaction(SIGINT, &g_previousSigintAction, nullptr) != 0) {
                PROXY_LOG_ERROR("Failed to restore previous SIGINT handler: {errorMessage}", std::strerror(errno));
            }
            closePipeLocked();
            throw std::system_error(error, std::generic_category(), "Failed to register SIGTERM handler");
        }

        const int readFd = g_pipeFd[0];
        g_watcherThread = std::thread([readFd]() {
            watcherLoop(readFd);
        });
        g_handlersInstalled = true;
    }

    void uninstallHandlersLocked() noexcept
    {
        if (!g_handlersInstalled) {
            return;
        }

        (void)sigaction(SIGINT, &g_previousSigintAction, nullptr);
        (void)sigaction(SIGTERM, &g_previousSigtermAction, nullptr);

        g_signalWriteFd.store(-1, std::memory_order_release);

        if (g_pipeFd[1] >= 0) {
            const char quit = kQuitByte;
            const ssize_t written = ::write(g_pipeFd[1], &quit, 1);
            (void)written;
        }

        if (g_watcherThread.joinable()) {
            if (g_watcherThread.get_id() == std::this_thread::get_id()) {
                g_watcherThread.detach();
            } else {
                g_watcherThread.join();
            }
        }

        closePipeLocked();
        g_shutdownRequested.store(false, std::memory_order_relaxed);
        g_handlersInstalled = false;
    }

} // namespace

PosixSignalManager::Subscription::Subscription(std::uint64_t id) noexcept
    : m_id(id)
{
}

PosixSignalManager::Subscription::~Subscription() noexcept
{
    reset();
}

PosixSignalManager::Subscription::Subscription(Subscription&& other) noexcept
    : m_id(std::exchange(other.m_id, 0))
{
}

PosixSignalManager::Subscription& PosixSignalManager::Subscription::operator=(Subscription&& other) noexcept
{
    if (this != &other) {
        reset();
        m_id = std::exchange(other.m_id, 0);
    }
    return *this;
}

void PosixSignalManager::Subscription::reset() noexcept
{
    if (m_id != 0) {
        const std::uint64_t id = std::exchange(m_id, 0);
        PosixSignalManager::unsubscribe(id);
    }
}

PosixSignalManager::Subscription::operator bool() const noexcept
{
    return m_id != 0;
}

PosixSignalManager::Subscription PosixSignalManager::subscribe(ShutdownCallback onShutdown)
{
    std::lock_guard lifecycleLock(g_lifecycleMutex);

    if (!g_handlersInstalled) {
        installHandlersLocked();
    }

    std::uint64_t id = 0;
    {
        std::lock_guard cbLock(g_callbacksMutex);
        id = g_nextSubscriberId++;
        g_subscribers.push_back(SubscriberEntry { id, std::move(onShutdown) });
    }
    return Subscription(id);
}

void PosixSignalManager::unsubscribe(std::uint64_t id) noexcept
{
    try {
        std::lock_guard lifecycleLock(g_lifecycleMutex);

        bool emptyAfterRemove = false;
        {
            std::lock_guard cbLock(g_callbacksMutex);
            auto it = std::remove_if(g_subscribers.begin(), g_subscribers.end(), [id](const SubscriberEntry& entry) {
                return entry.id == id;
            });
            g_subscribers.erase(it, g_subscribers.end());
            emptyAfterRemove = g_subscribers.empty();
        }

        if (emptyAfterRemove) {
            uninstallHandlersLocked();
        }
    } catch (...) {
    }
}

bool PosixSignalManager::isShutdownRequested() noexcept
{
    return g_shutdownRequested.load(std::memory_order_relaxed);
}

void PosixSignalManager::reset() noexcept
{
    g_shutdownRequested.store(false, std::memory_order_relaxed);
}

} // namespace Core::Handler
