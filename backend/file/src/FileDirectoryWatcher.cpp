#include "FileDirectoryWatcher.hpp"
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <thread>
#include <unistd.h>

#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
#define PROXY_FILE_WATCHER_KQUEUE 1
#include <sys/event.h>
#elif defined(__linux__)
#define PROXY_FILE_WATCHER_INOTIFY 1
#include <poll.h>
#include <sys/inotify.h>
#endif

namespace Proxy::Backend::File {

FileDirectoryWatcher::FileDirectoryWatcher(const std::filesystem::path& watchDir)
{
#if defined(PROXY_FILE_WATCHER_KQUEUE)
    int openFlags = O_RDONLY;
#ifdef O_EVTONLY
    openFlags = O_EVTONLY;
#elif defined(O_DIRECTORY)
    openFlags |= O_DIRECTORY;
#endif
#ifdef O_CLOEXEC
    openFlags |= O_CLOEXEC;
#endif
    m_watchFd.reset(::open(watchDir.c_str(), openFlags));
    if (!m_watchFd) {
        return;
    }

    m_eventFd.reset(::kqueue());
    if (!m_eventFd) {
        m_watchFd.reset();
        return;
    }

    struct kevent change { };
    EV_SET(
        &change,
        static_cast<uintptr_t>(m_watchFd.get()),
        EVFILT_VNODE,
        EV_ADD | EV_CLEAR,
        NOTE_WRITE | NOTE_EXTEND | NOTE_ATTRIB | NOTE_LINK | NOTE_RENAME,
        0,
        nullptr);

    if (::kevent(m_eventFd.get(), &change, 1, nullptr, 0, nullptr) < 0) {
        m_eventFd.reset();
        m_watchFd.reset();
    }
#elif defined(PROXY_FILE_WATCHER_INOTIFY)
    m_eventFd.reset(::inotify_init1(IN_NONBLOCK | IN_CLOEXEC));
    if (!m_eventFd) {
        return;
    }

    m_watchDescriptor = ::inotify_add_watch(
        m_eventFd.get(),
        watchDir.c_str(),
        IN_MOVED_TO | IN_CLOSE_WRITE | IN_CREATE);
    if (m_watchDescriptor < 0) {
        m_eventFd.reset();
    }
#else
    (void)watchDir;
#endif
}

bool FileDirectoryWatcher::waitForChange(
    std::chrono::nanoseconds timeout,
    std::deque<std::string>& hintedNames)
{
    if (timeout <= std::chrono::nanoseconds::zero()) {
        return false;
    }

#if defined(PROXY_FILE_WATCHER_KQUEUE)
    (void)hintedNames;
    if (m_eventFd) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (true) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return false;
            }
            const auto remainingNs = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now).count();
            struct timespec ts { };
            ts.tv_sec = static_cast<time_t>(remainingNs / 1'000'000'000LL);
            ts.tv_nsec = static_cast<long>(remainingNs % 1'000'000'000LL);

            struct kevent event { };
            const int rc = ::kevent(m_eventFd.get(), nullptr, 0, &event, 1, &ts);
            if (rc > 0) {
                return true;
            }
            if (rc == 0) {
                return false;
            }
            if (errno != EINTR) {
                break;
            }
        }
    }
#elif defined(PROXY_FILE_WATCHER_INOTIFY)
    if (m_eventFd && m_watchDescriptor >= 0) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (true) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return false;
            }
            const auto remainingMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            const int pollMs = static_cast<int>(std::max<long long>(1, remainingMs));

            struct pollfd pfd { };
            pfd.fd = m_eventFd.get();
            pfd.events = POLLIN;

            const int rc = ::poll(&pfd, 1, pollMs);
            if (rc == 0) {
                return false;
            }
            if (rc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }

            alignas(struct inotify_event) char buf[4096];
            bool overflow = false;
            while (true) {
                const ssize_t bytesRead = ::read(m_eventFd.get(), buf, sizeof(buf));
                if (bytesRead <= 0) {
                    break;
                }
                const char* ptr = buf;
                const char* const end = buf + bytesRead;
                while (ptr < end) {
                    const auto* ev = reinterpret_cast<const struct inotify_event*>(ptr);
                    if ((ev->mask & IN_Q_OVERFLOW) != 0) {
                        overflow = true;
                    } else if (ev->len > 0 && ev->name[0] != '\0' && ev->name[0] != '.') {
                        hintedNames.emplace_back(ev->name);
                    }
                    ptr += sizeof(struct inotify_event) + ev->len;
                }
            }
            if (overflow) {
                hintedNames.clear();
            }
            return true;
        }
    }
#else
    (void)hintedNames;
#endif

    // Fallback if OS event watcher is unavailable.
    const auto sleepTime = std::min(timeout, std::chrono::nanoseconds(std::chrono::milliseconds(1)));
    std::this_thread::sleep_for(sleepTime);
    return false;
}

} // namespace Proxy::Backend::File
