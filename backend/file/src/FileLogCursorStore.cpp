#include "FileLogCursorStore.hpp"
#include "FileLogFormat.hpp"
#include <cctype>
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <unistd.h>

namespace Proxy::Backend::File {

namespace {

    struct DirCloser {
        void operator()(DIR* dir) const noexcept
        {
            if (dir != nullptr) {
                ::closedir(dir);
            }
        }
    };

    bool endsWith(std::string_view str, std::string_view suffix) noexcept
    {
        return str.size() >= suffix.size()
            && str.substr(str.size() - suffix.size()) == suffix;
    }

} // namespace

std::string FileLogCursorStore::sanitizeConsumerId(std::string_view consumerId)
{
    std::string out;
    out.reserve(consumerId.empty() ? 7 : consumerId.size());
    for (const char c : consumerId) {
        const auto uc = static_cast<unsigned char>(c);
        out.push_back((std::isalnum(uc) || c == '_' || c == '-') ? c : '_');
    }
    return out.empty() ? std::string("default") : out;
}

FileLogCursorStore::FileLogCursorStore(const std::filesystem::path& logDir, std::string_view consumerId)
    : m_cursorsDir(logDir / "cursors")
{
    m_cursorFileName = sanitizeConsumerId(consumerId) + ".cur";

    std::error_code ec;
    std::filesystem::create_directories(m_cursorsDir, ec);
    m_cursorsDirFd.reset(FileLogFormat::openDirFd(m_cursorsDir));

    // Initialize generation counter from any existing cursor so ping-pong slots remain monotonic across restarts.
    std::uint64_t existingGen = 0;
    if (readCursorFile(m_cursorsDirFd.get(), m_cursorFileName.c_str(), &existingGen)) {
        m_generation = existingGen;
    }
}

bool FileLogCursorStore::ensureCursorFd() const noexcept
{
    if (m_cursorFd) {
        return true;
    }
    if (!m_cursorsDirFd) {
        return false;
    }

    int openFlags = O_RDWR | O_CREAT;
#ifdef O_CLOEXEC
    openFlags |= O_CLOEXEC;
#endif
    m_cursorFd.reset(::openat(m_cursorsDirFd.get(), m_cursorFileName.c_str(), openFlags, 0644));
    return static_cast<bool>(m_cursorFd);
}

std::optional<LogCursor> FileLogCursorStore::readCursorFile(
    int dirFd,
    const char* fileName,
    std::uint64_t* outGeneration) noexcept
{
    if (dirFd < 0 || fileName == nullptr) {
        return std::nullopt;
    }

    int openFlags = O_RDONLY;
#ifdef O_CLOEXEC
    openFlags |= O_CLOEXEC;
#endif
    Common::Io::UniqueFd fd(::openat(dirFd, fileName, openFlags));
    if (!fd) {
        return std::nullopt;
    }

    constexpr std::size_t kSlotSize = LogCursorHeader::kEncodedSize;
    std::byte buf[kSlotSize * 2];
    std::size_t total = 0;
    while (total < sizeof(buf)) {
        const ssize_t n = ::read(fd.get(), buf + total, sizeof(buf) - total);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::nullopt;
        }
        if (n == 0) {
            break;
        }
        total += static_cast<std::size_t>(n);
    }

    std::optional<LogCursorHeader> best;
    if (total >= kSlotSize) {
        if (auto s0 = LogCursorHeader::decode(Common::Compat::span<const std::byte>(buf, kSlotSize))) {
            best = *s0;
        }
    }
    if (total >= kSlotSize * 2) {
        if (auto s1 = LogCursorHeader::decode(Common::Compat::span<const std::byte>(buf + kSlotSize, kSlotSize))) {
            if (!best || s1->generation >= best->generation) {
                best = *s1;
            }
        }
    }

    if (!best) {
        return std::nullopt;
    }
    if (outGeneration != nullptr) {
        *outGeneration = best->generation;
    }
    return LogCursor { best->segmentId, best->byteOffset };
}

std::optional<LogCursor> FileLogCursorStore::load() const noexcept
{
    std::uint64_t gen = 0;
    auto cursor = readCursorFile(m_cursorsDirFd.get(), m_cursorFileName.c_str(), &gen);
    if (cursor && gen > m_generation) {
        m_generation = gen;
    }
    return cursor;
}

bool FileLogCursorStore::save(LogCursor cursor) const noexcept
{
    if (!ensureCursorFd()) {
        return false;
    }

    const std::uint64_t nextGen = ++m_generation;
    std::byte buf[LogCursorHeader::kEncodedSize];
    LogCursorHeader {
        .generation = nextGen,
        .segmentId = cursor.segmentId,
        .byteOffset = cursor.byteOffset,
    }
        .encode(buf);

    const off_t slotOffset = static_cast<off_t>((nextGen & 1ULL) * LogCursorHeader::kEncodedSize);
    std::size_t writtenTotal = 0;
    while (writtenTotal < sizeof(buf)) {
        const ssize_t n = ::pwrite(
            m_cursorFd.get(), buf + writtenTotal, sizeof(buf) - writtenTotal, slotOffset + static_cast<off_t>(writtenTotal));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        writtenTotal += static_cast<std::size_t>(n);
    }
    return true;
}

std::optional<std::uint64_t> FileLogCursorStore::minActiveSegmentId() const noexcept
{
    if (!m_cursorsDirFd) {
        return std::nullopt;
    }

    int scanFlags = O_RDONLY | O_DIRECTORY;
#ifdef O_CLOEXEC
    scanFlags |= O_CLOEXEC;
#endif
    const int scanFd = ::openat(m_cursorsDirFd.get(), ".", scanFlags);
    if (scanFd < 0) {
        return std::nullopt;
    }

    std::unique_ptr<DIR, DirCloser> dir(::fdopendir(scanFd));
    if (!dir) {
        ::close(scanFd);
        return std::nullopt;
    }

    std::optional<std::uint64_t> minId;
    while (const struct dirent* entry = ::readdir(dir.get())) {
        const std::string_view name(entry->d_name);
        if (name.empty() || name.front() == '.' || !endsWith(name, ".cur")) {
            continue;
        }
        if (const auto cursor = readCursorFile(m_cursorsDirFd.get(), entry->d_name)) {
            if (!minId || cursor->segmentId < *minId) {
                minId = cursor->segmentId;
            }
        }
    }

    return minId;
}

} // namespace Proxy::Backend::File
