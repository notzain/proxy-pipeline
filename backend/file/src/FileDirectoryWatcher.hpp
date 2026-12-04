#pragma once

#include "common/io/UniqueFd.hpp"
#include <chrono>
#include <deque>
#include <filesystem>
#include <string>

namespace Proxy::Backend::File {

/**
 * @brief OS-native directory change watcher for FileInputChannel.
 *
 * Uses `kqueue` (`EVFILT_VNODE` + `NOTE_WRITE`) on macOS/BSD and `inotify`
 * (`IN_MOVED_TO | IN_CLOSE_WRITE | IN_CREATE`) on Linux so idle receivers wake
 * up in microseconds instead of sleeping on fixed polling intervals. Falls back
 * to capped short sleeps if OS watcher initialization fails.
 */
class FileDirectoryWatcher {
public:
    explicit FileDirectoryWatcher(const std::filesystem::path& watchDir);
    ~FileDirectoryWatcher() = default;

    FileDirectoryWatcher(const FileDirectoryWatcher&) = delete;
    FileDirectoryWatcher& operator=(const FileDirectoryWatcher&) = delete;
    FileDirectoryWatcher(FileDirectoryWatcher&&) = delete;
    FileDirectoryWatcher& operator=(FileDirectoryWatcher&&) = delete;

    /**
     * @brief Blocks until the watched directory changes or @p timeout expires.
     *
     * On Linux (`inotify`), newly published filenames are appended directly to
     * @p hintedNames so the caller can avoid a full directory rescan.
     *
     * @param timeout Maximum duration to wait.
     * @param hintedNames Queue to append event-provided filenames (when supported by the OS).
     * @return true if a change event was observed; false on timeout.
     */
    bool waitForChange(
        std::chrono::nanoseconds timeout,
        std::deque<std::string>& hintedNames);

private:
    Common::Io::UniqueFd m_eventFd;
    Common::Io::UniqueFd m_watchFd;
    int m_watchDescriptor { -1 };
};

} // namespace Proxy::Backend::File
