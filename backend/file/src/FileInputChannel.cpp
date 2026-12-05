#include "backend/file/FileInputChannel.hpp"
#include "FileDirectoryWatcher.hpp"
#include "FileInFlightRegistry.hpp"
#include "FileLogReader.hpp"
#include "FileSegmentFormat.hpp"
#include "backend/memory/Lease.hpp"
#include "backend/memory/Settlement.hpp"
#include "common/io/MappedFile.hpp"
#include "common/io/UniqueFd.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <random>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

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

    int openDirectoryFd(const std::filesystem::path& dir) noexcept
    {
        int flags = O_RDONLY | O_DIRECTORY;
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
        return ::open(dir.c_str(), flags);
    }

    std::uint64_t generateRetryInstanceId() noexcept
    {
        try {
            std::random_device rd;
            const std::uint64_t hi = static_cast<std::uint64_t>(rd());
            const std::uint64_t lo = static_cast<std::uint64_t>(rd());
            return (hi << 32) ^ lo ^ static_cast<std::uint64_t>(::getpid());
        } catch (...) {
            const auto now = static_cast<std::uint64_t>(
                std::chrono::steady_clock::now().time_since_epoch().count());
            return now ^ (static_cast<std::uint64_t>(::getpid()) << 32);
        }
    }

    std::string_view describeFileLease(const void* raw) noexcept
    {
        const auto* const ctx = static_cast<const FileLeaseContext*>(raw);
        return (ctx != nullptr && ctx->hasPoolBlock) ? "file:pooled" : "file:mmap";
    }

    void settleFileLease(void* raw, ::Backend::Settlement outcome) noexcept
    {
        auto* const ctx = static_cast<FileLeaseContext*>(raw);
        if (ctx == nullptr || !ctx->registry) {
            return;
        }

        try {
            if (outcome == ::Backend::Settlement::Ack || outcome == ::Backend::Settlement::Reject) {
                if (ctx->registry->dirFd && ::unlinkat(ctx->registry->dirFd.get(), ctx->fileName.c_str(), 0) != 0) {
                    if (errno != ENOENT) {
                        PROXY_LOG_WARN("Could not delete settled file '{fileName}': {errorMessage}",
                            ctx->fileName, std::strerror(errno));
                    }
                } else {
                    PROXY_LOG_DEBUG("Deleted settled file '{fileName}'", ctx->fileName);
                }
            }

            std::lock_guard<std::mutex> lock(ctx->registry->mutex);
            ctx->registry->activeFiles.erase(ctx->fileName);
        } catch (...) {
        }
    }

    void deleteFileLease(void* raw) noexcept
    {
        auto* const ctx = static_cast<FileLeaseContext*>(raw);
        if (ctx == nullptr) {
            return;
        }
        if (ctx->hasPoolBlock && ctx->pool) {
            ctx->pool->release(ctx->blockIndex);
            ctx->pool.reset();
            ctx->hasPoolBlock = false;
        }
        ctx->fileName.clear();
        auto registry = std::move(ctx->registry);
        if (registry) {
            registry->contextPool.recycleRaw(ctx);
        } else {
            delete ctx;
        }
    }

    std::string_view describeSegmentFrameLease(const void* raw) noexcept
    {
        const auto* const ctx = static_cast<const SegmentFrameLeaseContext*>(raw);
        return (ctx != nullptr && ctx->segment && ctx->segment->hasPoolBlock)
            ? "file:segment-pooled"
            : "file:segment-mmap";
    }

    void settleSegmentFrameLease(void* raw, ::Backend::Settlement outcome) noexcept
    {
        auto* const ctx = static_cast<SegmentFrameLeaseContext*>(raw);
        if (ctx == nullptr || !ctx->segment || !ctx->segment->registry) {
            return;
        }

        auto& seg = *ctx->segment;
        auto& reg = *seg.registry;

        try {
            if (outcome == ::Backend::Settlement::Release && reg.dirFd) {
                // Re-emit only the released payload as a 1-frame .seg file so already-acked
                // sibling frames in the original segment are never duplicated.
                const std::uint64_t seq = reg.retrySequence.fetch_add(1, std::memory_order_relaxed);
                char nameBuf[64];
                FileSegmentFormat::formatSegmentFileNames(nameBuf, reg.retryInstanceId, seq);
                const Common::Compat::span<const std::byte> single[1] = { ctx->payload };
                std::error_code ec;
                if (!FileSegmentFormat::writeSegment(
                        reg.dirFd.get(),
                        nameBuf,
                        nameBuf + 5,
                        Common::Compat::span<const Common::Compat::span<const std::byte>>(single, 1),
                        ec)) {
                    PROXY_LOG_WARN("Failed to re-emit released segment frame from '{fileName}': {errorMessage}",
                        seg.fileName, ec.message());
                }
            }

            if (seg.remainingFrames.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                if (reg.dirFd && ::unlinkat(reg.dirFd.get(), seg.fileName.c_str(), 0) != 0) {
                    if (errno != ENOENT) {
                        PROXY_LOG_WARN("Could not delete settled segment '{fileName}': {errorMessage}",
                            seg.fileName, std::strerror(errno));
                    }
                } else {
                    PROXY_LOG_DEBUG("Deleted settled segment '{fileName}'", seg.fileName);
                }

                std::lock_guard<std::mutex> lock(reg.mutex);
                reg.activeFiles.erase(seg.fileName);
            }
        } catch (...) {
        }
    }

    void deleteSegmentFrameLease(void* raw) noexcept
    {
        auto* const ctx = static_cast<SegmentFrameLeaseContext*>(raw);
        if (ctx == nullptr) {
            return;
        }
        auto segment = std::move(ctx->segment);
        auto registry = segment ? segment->registry : nullptr;
        ctx->payload = { };
        if (registry) {
            registry->segmentFramePool.recycleRaw(ctx);
        } else {
            delete ctx;
        }
    }

    bool readFdIntoBuffer(
        int fd,
        std::size_t fileSize,
        Common::Compat::span<std::byte> destination,
        std::error_code& outError) noexcept
    {
        if (fileSize > destination.size()) {
            outError = std::make_error_code(std::errc::message_size);
            return false;
        }

        std::byte* cursor = destination.data();
        std::size_t remaining = fileSize;
        while (remaining > 0) {
            const ssize_t bytesRead = ::read(fd, cursor, remaining);
            if (bytesRead < 0) {
                if (errno == EINTR) {
                    continue;
                }
                outError = std::error_code(errno, std::generic_category());
                return false;
            }
            if (bytesRead == 0) {
                outError = std::make_error_code(std::errc::io_error);
                return false;
            }
            cursor += bytesRead;
            remaining -= static_cast<std::size_t>(bytesRead);
        }
        return true;
    }

} // namespace

FileInputChannel::FileInputChannel(
    std::string name,
    std::filesystem::path watchDir,
    std::shared_ptr<Common::Memory::BufferPool> pool,
    FileTransportMode mode,
    FileLogOptions logOptions)
    : ::Backend::IInputChannel(std::move(name))
    , m_watchDir(std::move(watchDir))
    , m_mode(mode)
    , m_poolWindow(std::move(pool))
    , m_inFlight(std::make_shared<FileInFlightRegistry>())
{
    std::error_code ec;
    std::filesystem::create_directories(m_watchDir, ec);
    m_inFlight->dirFd.reset(openDirectoryFd(m_watchDir));
    m_inFlight->retryInstanceId = generateRetryInstanceId();
    m_watcher = std::make_unique<FileDirectoryWatcher>(m_watchDir);
    if (m_mode == FileTransportMode::Log) {
        const std::string_view consumerId = logOptions.consumerId.empty()
            ? std::string_view(this->name())
            : std::string_view(logOptions.consumerId);
        m_logReader = std::make_unique<FileLogReader>(m_watchDir, consumerId);
    }
    PROXY_LOG_INFO("Watching directory: '{directory}' (mode={mode})",
        m_watchDir.string(),
        toString(m_mode));
}

FileInputChannel::~FileInputChannel() = default;

bool FileInputChannel::scanDirectory(std::error_code& outError)
{
    if (!m_inFlight->dirFd) {
        outError = std::make_error_code(std::errc::bad_file_descriptor);
        return false;
    }

    int scanFlags = O_RDONLY | O_DIRECTORY;
#ifdef O_CLOEXEC
    scanFlags |= O_CLOEXEC;
#endif
    const int scanFd = ::openat(m_inFlight->dirFd.get(), ".", scanFlags);
    if (scanFd < 0) {
        outError = std::error_code(errno, std::generic_category());
        return false;
    }

    std::unique_ptr<DIR, DirCloser> dir(::fdopendir(scanFd));
    if (!dir) {
        const int err = errno;
        ::close(scanFd);
        outError = std::error_code(err, std::generic_category());
        return false;
    }

    const std::size_t initialSize = m_pendingFiles.size();
    while (true) {
        errno = 0;
        const struct dirent* entry = ::readdir(dir.get());
        if (entry == nullptr) {
            if (errno != 0) {
                outError = std::error_code(errno, std::generic_category());
                return false;
            }
            break;
        }

        const char* const name = entry->d_name;
        if (name[0] == '\0' || name[0] == '.') {
            continue;
        }
#ifdef DT_REG
        if (entry->d_type != DT_REG && entry->d_type != DT_UNKNOWN) {
            continue;
        }
#endif
        m_pendingFiles.emplace_back(name);
    }

    if (m_pendingFiles.size() > initialSize) {
        std::lock_guard<std::mutex> lock(m_inFlight->mutex);
        if (!m_inFlight->activeFiles.empty()) {
            auto beginIt = m_pendingFiles.begin() + static_cast<std::ptrdiff_t>(initialSize);
            m_pendingFiles.erase(
                std::remove_if(beginIt, m_pendingFiles.end(), [&](const std::string& candidate) {
                    return m_inFlight->isActiveLocked(candidate);
                }),
                m_pendingFiles.end());
        }
    }

    return true;
}

FileInputChannel::BatchResult FileInputChannel::receiveLogBatch(
    Common::Compat::span<::Backend::IngressFrame> frames,
    Timeout timeout)
{
    if (!m_logReader) {
        return BatchResult::err({ 0, Common::Net::ReceiveFailure { std::make_error_code(std::errc::invalid_argument) } });
    }

    const std::size_t poolBudget = m_poolWindow.prepare(frames.size());
    if (poolBudget == 0) {
        return BatchResult::err({ 0, Common::Net::ReceiveTimeout { } });
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
        std::size_t poolUsed = 0;
        std::error_code ec;
        const std::size_t received = m_logReader->readBatch(frames, m_poolWindow, poolUsed, ec);
        m_poolWindow.consumeFirst(poolUsed);
        if (ec) {
            return BatchResult::err({ received, Common::Net::ReceiveFailure { ec } });
        }
        if (received > 0) {
            return BatchResult::ok(received);
        }

        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            break;
        }

        auto waitBudget = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now);
        // Appends to an existing file don't always trigger directory-level events; cap wait while tailing.
        if (m_logReader->isTailingActiveSegment() || m_logReader->hasInFlight()) {
            waitBudget = std::min(waitBudget, std::chrono::nanoseconds(std::chrono::milliseconds(5)));
        }
        m_pendingFiles.clear();
        m_watcher->waitForChange(waitBudget, m_pendingFiles);
    }

    return BatchResult::err({ 0, Common::Net::ReceiveTimeout { } });
}

FileInputChannel::BatchResult FileInputChannel::receiveBatch(
    Common::Compat::span<::Backend::IngressFrame> frames,
    Timeout timeout)
{
    if (frames.empty()) {
        return BatchResult::err({ 0, Common::Net::ReceiveFailure { std::make_error_code(std::errc::invalid_argument) } });
    }
    for (auto& frame : frames) {
        frame.reset();
    }

    if (m_mode == FileTransportMode::Log) {
        return receiveLogBatch(frames, timeout);
    }

    std::size_t received = 0;
    if (m_mode == FileTransportMode::Batch && !m_bufferedFrames.empty()) {
        while (!m_bufferedFrames.empty() && received < frames.size()) {
            frames[received++] = std::move(m_bufferedFrames.front());
            m_bufferedFrames.pop_front();
        }
        return BatchResult::ok(received);
    }

    const std::size_t poolBudget = m_poolWindow.prepare(frames.size());
    if (poolBudget == 0) {
        return BatchResult::err({ 0, Common::Net::ReceiveTimeout { } });
    }
    const std::size_t batchLimit = (m_mode == FileTransportMode::Batch) ? frames.size() : poolBudget;

    const auto failBatch = [&](std::size_t count, std::size_t poolUsed, std::error_code ec) {
        m_poolWindow.consumeFirst(poolUsed);
        return BatchResult::err({ count, Common::Net::ReceiveFailure { ec } });
    };

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::size_t poolUsed = 0;
    std::vector<Common::Compat::span<const std::byte>> parsedSegmentFrames;

    int openFlags = O_RDONLY;
#ifdef O_CLOEXEC
    openFlags |= O_CLOEXEC;
#endif

    while (true) {
        if (m_pendingFiles.empty()) {
            std::error_code ec;
            if (!scanDirectory(ec)) {
                return failBatch(received, poolUsed, ec);
            }
        }

        while (!m_pendingFiles.empty() && received < batchLimit) {
            if (poolUsed >= poolBudget) {
                break;
            }

            std::string fileName = std::move(m_pendingFiles.front());
            m_pendingFiles.pop_front();

            {
                std::lock_guard<std::mutex> lock(m_inFlight->mutex);
                if (!m_inFlight->activeFiles.insert(fileName).second) {
                    continue;
                }
            }

            const auto releaseInFlight = [&]() {
                std::lock_guard<std::mutex> lock(m_inFlight->mutex);
                m_inFlight->activeFiles.erase(fileName);
            };

            Common::Io::UniqueFd fd(::openat(m_inFlight->dirFd.get(), fileName.c_str(), openFlags));
            if (!fd) {
                const int err = errno;
                releaseInFlight();
                if (err == ENOENT) {
                    continue;
                }
                return failBatch(received, poolUsed, std::error_code(err, std::generic_category()));
            }

            struct stat st { };
            if (::fstat(fd.get(), &st) != 0) {
                const int err = errno;
                releaseInFlight();
                return failBatch(received, poolUsed, std::error_code(err, std::generic_category()));
            }
            if (!S_ISREG(st.st_mode)) {
                releaseInFlight();
                continue;
            }

            const auto fileSize = static_cast<std::size_t>(st.st_size);
            auto& poolSlot = m_poolWindow[poolUsed];

            if (m_mode == FileTransportMode::Batch) {
                auto segState = std::make_shared<SegmentLeaseState>();
                segState->registry = m_inFlight;

                Common::Compat::span<const std::byte> segmentSpan;
                bool usedPoolSlot = false;
                if (fileSize <= poolSlot.writable.size()) {
                    std::error_code ec;
                    if (!readFdIntoBuffer(fd.get(), fileSize, poolSlot.writable, ec)) {
                        releaseInFlight();
                        return failBatch(received, poolUsed, ec);
                    }
                    segState->pool = m_poolWindow.pool();
                    segState->blockIndex = poolSlot.blockIndex;
                    segState->hasPoolBlock = true;
                    segmentSpan = Common::Compat::span<const std::byte>(poolSlot.writable.data(), fileSize);
                    poolSlot.pool = nullptr;
                    poolSlot.writable = { };
                    usedPoolSlot = true;
                } else {
                    auto mapped = Common::Io::MappedFile::fromFd(fd.get(), fileSize);
                    if (!mapped) {
                        releaseInFlight();
                        return failBatch(received, poolUsed, std::make_error_code(std::errc::io_error));
                    }
                    segState->mappedFile = std::move(*mapped);
                    segmentSpan = segState->mappedFile.span();
                }

                segState->fileName = std::move(fileName);

                if (!FileSegmentFormat::parseSegment(segmentSpan, parsedSegmentFrames)) {
                    PROXY_LOG_ERROR_EVERY(std::chrono::seconds(5),
                        "Invalid PXSG segment file '{fileName}' in batch-mode directory '{directory}'",
                        segState->fileName, m_watchDir.string());
                    if (usedPoolSlot) {
                        ++poolUsed;
                    }
                    {
                        std::lock_guard<std::mutex> lock(m_inFlight->mutex);
                        m_inFlight->activeFiles.erase(segState->fileName);
                    }
                    return failBatch(received, poolUsed, std::make_error_code(std::errc::bad_message));
                }

                if (usedPoolSlot) {
                    ++poolUsed;
                }

                if (parsedSegmentFrames.empty()) {
                    if (m_inFlight->dirFd) {
                        (void)::unlinkat(m_inFlight->dirFd.get(), segState->fileName.c_str(), 0);
                    }
                    std::lock_guard<std::mutex> lock(m_inFlight->mutex);
                    m_inFlight->activeFiles.erase(segState->fileName);
                    continue;
                }

                segState->remainingFrames.store(parsedSegmentFrames.size(), std::memory_order_relaxed);

                for (const auto& payloadSpan : parsedSegmentFrames) {
                    auto ctxHandle = m_inFlight->segmentFramePool.acquire();
                    if (!ctxHandle) {
                        // Settle any frames that couldn't be constructed as released so remainingFrames balances.
                        segState->remainingFrames.fetch_sub(1, std::memory_order_acq_rel);
                        return failBatch(received, poolUsed, std::make_error_code(std::errc::not_enough_memory));
                    }

                    auto* ctx = ctxHandle.release();
                    ctx->segment = segState;
                    ctx->payload = payloadSpan;

                    auto lease = ::Backend::Lease::make<
                        SegmentFrameLeaseContext,
                        &settleSegmentFrameLease,
                        &deleteSegmentFrameLease,
                        &describeSegmentFrameLease>(ctx);

                    if (received < frames.size()) {
                        frames[received++].assign(payloadSpan, std::move(lease), ::Backend::PayloadFormat::Enveloped);
                    } else {
                        ::Backend::IngressFrame buffered;
                        buffered.assign(payloadSpan, std::move(lease), ::Backend::PayloadFormat::Enveloped);
                        m_bufferedFrames.push_back(std::move(buffered));
                    }
                }
                continue;
            }

            if (fileSize <= poolSlot.writable.size()) {
                std::error_code ec;
                if (!readFdIntoBuffer(fd.get(), fileSize, poolSlot.writable, ec)) {
                    releaseInFlight();
                    return failBatch(received, poolUsed, ec);
                }

                auto ctxHandle = m_inFlight->contextPool.acquire();
                if (!ctxHandle) {
                    releaseInFlight();
                    return failBatch(received, poolUsed, std::make_error_code(std::errc::not_enough_memory));
                }

                auto* ctx = ctxHandle.release();
                ctx->registry = m_inFlight;
                ctx->fileName = std::move(fileName);
                ctx->pool = m_poolWindow.pool();
                ctx->blockIndex = poolSlot.blockIndex;
                ctx->hasPoolBlock = true;
                poolSlot.pool = nullptr;

                const auto span = Common::Compat::span<const std::byte>(poolSlot.writable.data(), fileSize);
                poolSlot.writable = { };
                auto lease = ::Backend::Lease::make<FileLeaseContext, &settleFileLease, &deleteFileLease, &describeFileLease>(ctx);
                frames[received].assign(span, std::move(lease), ::Backend::PayloadFormat::Enveloped);
                ++poolUsed;
                ++received;
            } else {
                auto mapped = Common::Io::MappedFile::fromFd(fd.get(), fileSize);
                if (!mapped) {
                    releaseInFlight();
                    return failBatch(received, poolUsed, std::make_error_code(std::errc::io_error));
                }

                auto ctxHandle = m_inFlight->contextPool.acquire();
                if (!ctxHandle) {
                    releaseInFlight();
                    return failBatch(received, poolUsed, std::make_error_code(std::errc::not_enough_memory));
                }

                auto* ctx = ctxHandle.release();
                ctx->registry = m_inFlight;
                ctx->fileName = std::move(fileName);
                ctx->pool.reset();
                ctx->blockIndex = 0;
                ctx->hasPoolBlock = false;

                auto lease = ::Backend::Lease::make<FileLeaseContext, &settleFileLease, &deleteFileLease, &describeFileLease>(ctx);
                frames[received].assign(std::move(*mapped), std::move(lease), ::Backend::PayloadFormat::Enveloped);
                ++received;
            }
        }

        if (received > 0) {
            m_poolWindow.consumeFirst(poolUsed);
            return BatchResult::ok(received);
        }

        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            break;
        }

        auto waitBudget = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now);
        if (m_inFlight->hasActiveFiles()) {
            waitBudget = std::min(waitBudget, std::chrono::nanoseconds(std::chrono::milliseconds(5)));
        }
        m_watcher->waitForChange(waitBudget, m_pendingFiles);
    }

    return BatchResult::err({ 0, Common::Net::ReceiveTimeout { } });
}

} // namespace Proxy::Backend::File
