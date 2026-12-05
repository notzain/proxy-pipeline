#include "FileLogReader.hpp"
#include "FileLogFormat.hpp"
#include "backend/memory/Lease.hpp"
#include "backend/memory/Settlement.hpp"
#include "common/hash/Crc32.hpp"
#include "common/memory/BufferPool.hpp"
#include "common/memory/ObjectPool.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <cerrno>
#include <deque>
#include <fcntl.h>
#include <mutex>
#include <optional>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace Proxy::Backend::File {

struct LogInFlightRecord {
    enum class Status : std::uint8_t {
        Pending,
        Settled
    };

    std::uint64_t seqId { 0 };
    std::uint64_t segmentId { 0 };
    std::uint64_t startOffset { 0 };
    std::uint64_t endOffset { 0 };
    Status status { Status::Pending };
};

/**
 * @brief Shared backing buffer for zero-copy frames sliced out of a single batched `pread()`.
 */
struct LogChunkBacking {
    std::shared_ptr<Common::Memory::BufferPool> pool;
    std::uint32_t blockIndex { 0 };
    bool hasPoolBlock { false };
    std::vector<std::byte> ownedBuffer;
    void* mappedPtr { nullptr };
    std::size_t mappedSize { 0 };

    ~LogChunkBacking() noexcept
    {
        if (mappedPtr != nullptr && mappedSize > 0) {
            ::munmap(mappedPtr, mappedSize);
            mappedPtr = nullptr;
            mappedSize = 0;
        }
        if (hasPoolBlock && pool) {
            pool->release(blockIndex);
            pool.reset();
            hasPoolBlock = false;
        }
    }
};

struct LogLeaseContext {
    std::shared_ptr<LogInFlightState> state;
    std::shared_ptr<LogChunkBacking> chunk;
    std::uint64_t seqId { 0 };
};

struct LogInFlightState {
    Common::Io::UniqueFd dirFd;
    FileLogCursorStore cursorStore;
    std::mutex mutex;
    std::deque<LogInFlightRecord> inFlight;
    LogCursor committedCursor { };
    bool hasCommittedCursor { false };
    std::optional<LogCursor> rewindTarget;
    std::uint64_t sealedThroughSegmentId { 0 };
    Common::Memory::ObjectPool<LogLeaseContext> leasePool { 256, true };

    LogInFlightState(const std::filesystem::path& logDir, std::string_view consumerId)
        : dirFd(FileLogFormat::openDirFd(logDir))
        , cursorStore(logDir, consumerId)
    {
    }

    void reclaimSealedSegmentsLocked() const noexcept
    {
        if (!dirFd) {
            return;
        }
        const auto minActive = cursorStore.minActiveSegmentId();
        if (!minActive) {
            return;
        }

        for (const std::uint64_t segId : FileLogFormat::listSegmentIds(dirFd.get())) {
            if (segId < *minActive) {
                char nameBuf[32];
                FileLogFormat::formatSegmentFileName(nameBuf, segId);
                if (::unlinkat(dirFd.get(), nameBuf, 0) == 0) {
                    PROXY_LOG_DEBUG("Reclaimed consumed log segment '{fileName}'", std::string_view(nameBuf));
                }
            }
        }
    }

    void advanceWatermarkLocked() noexcept
    {
        const std::uint64_t prevSegmentId = hasCommittedCursor ? committedCursor.segmentId : 0;
        bool advanced = false;
        while (!inFlight.empty() && inFlight.front().status == LogInFlightRecord::Status::Settled) {
            const auto& front = inFlight.front();
            if (!hasCommittedCursor
                || front.segmentId > committedCursor.segmentId
                || (front.segmentId == committedCursor.segmentId && front.endOffset > committedCursor.byteOffset)) {
                committedCursor = LogCursor { front.segmentId, front.endOffset };
                hasCommittedCursor = true;
                advanced = true;
            }
            inFlight.pop_front();
        }

        if (inFlight.empty() && !rewindTarget && hasCommittedCursor
            && committedCursor.segmentId <= sealedThroughSegmentId) {
            committedCursor = LogCursor { sealedThroughSegmentId + 1, FileLogHeader::kEncodedSize };
            advanced = true;
        }

        if (advanced) {
            (void)cursorStore.save(committedCursor);
            if (committedCursor.segmentId > prevSegmentId) {
                reclaimSealedSegmentsLocked();
            }
        }
    }
};

namespace {

    constexpr std::size_t kMaxBatchReadBytes = 256ULL * 1024ULL;

    std::string_view describeLogLease(const void* raw) noexcept
    {
        const auto* const ctx = static_cast<const LogLeaseContext*>(raw);
        if (ctx != nullptr && ctx->chunk) {
            if (ctx->chunk->mappedPtr != nullptr) {
                return "file:log-mmap";
            }
            if (ctx->chunk->hasPoolBlock) {
                return "file:log-pooled";
            }
        }
        return "file:log-chunk";
    }

    void settleLogLeaseBatch(void* const* raws, const ::Backend::Settlement* outcomes, std::size_t count) noexcept
    {
        if (raws == nullptr || outcomes == nullptr || count == 0) {
            return;
        }

        std::shared_ptr<LogInFlightState> state;
        for (std::size_t i = 0; i < count; ++i) {
            auto* const ctx = static_cast<LogLeaseContext*>(raws[i]);
            if (ctx != nullptr && ctx->state) {
                state = ctx->state;
                break;
            }
        }
        if (!state) {
            return;
        }

        try {
            std::lock_guard<std::mutex> lock(state->mutex);
            bool anySettled = false;
            for (std::size_t i = 0; i < count; ++i) {
                auto* const ctx = static_cast<LogLeaseContext*>(raws[i]);
                if (ctx == nullptr || ctx->state != state) {
                    continue;
                }
                auto it = std::find_if(state->inFlight.begin(), state->inFlight.end(),
                    [seq = ctx->seqId](const LogInFlightRecord& rec) { return rec.seqId == seq; });
                if (it == state->inFlight.end()) {
                    continue;
                }

                if (outcomes[i] == ::Backend::Settlement::Ack || outcomes[i] == ::Backend::Settlement::Reject) {
                    it->status = LogInFlightRecord::Status::Settled;
                    anySettled = true;
                } else {
                    const LogCursor target { it->segmentId, it->startOffset };
                    if (!state->rewindTarget
                        || target.segmentId < state->rewindTarget->segmentId
                        || (target.segmentId == state->rewindTarget->segmentId
                            && target.byteOffset < state->rewindTarget->byteOffset)) {
                        state->rewindTarget = target;
                    }
                    state->inFlight.erase(it);
                }
            }
            if (anySettled) {
                state->advanceWatermarkLocked();
            }
        } catch (...) {
        }
    }

    void settleLogLease(void* raw, ::Backend::Settlement outcome) noexcept
    {
        settleLogLeaseBatch(&raw, &outcome, 1);
    }

    void deleteLogLease(void* raw) noexcept
    {
        auto* const ctx = static_cast<LogLeaseContext*>(raw);
        if (ctx == nullptr) {
            return;
        }
        ctx->chunk.reset();
        auto state = std::move(ctx->state);
        if (state) {
            state->leasePool.recycleRaw(ctx);
        } else {
            delete ctx;
        }
    }

    bool preadExact(int fd, std::byte* dst, std::size_t len, std::uint64_t offset, std::size_t& outRead, std::error_code& outError) noexcept
    {
        outRead = 0;
        while (outRead < len) {
            const ssize_t n = ::pread(fd, dst + outRead, len - outRead, static_cast<off_t>(offset + outRead));
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                outError = std::error_code(errno, std::generic_category());
                return false;
            }
            if (n == 0) {
                return true;
            }
            outRead += static_cast<std::size_t>(n);
        }
        return true;
    }

} // namespace

FileLogReader::FileLogReader(const std::filesystem::path& logDir, std::string_view consumerId)
    : m_state(std::make_shared<LogInFlightState>(logDir, consumerId))
{
    if (const auto saved = m_state->cursorStore.load()) {
        m_currentSegmentId = saved->segmentId;
        m_readOffset = std::max<std::uint64_t>(saved->byteOffset, FileLogHeader::kEncodedSize);
        m_hasPosition = true;
        m_state->committedCursor = *saved;
        m_state->hasCommittedCursor = true;
    }
}

bool FileLogReader::hasInFlight() const noexcept
{
    std::lock_guard<std::mutex> lock(m_state->mutex);
    return !m_state->inFlight.empty();
}

bool FileLogReader::isTailingActiveSegment() const noexcept
{
    return static_cast<bool>(m_currentFd);
}

bool FileLogReader::hasNewerSegment() const
{
    const auto segments = FileLogFormat::listSegmentIds(m_state->dirFd.get());
    return std::upper_bound(segments.begin(), segments.end(), m_currentSegmentId) != segments.end();
}

void FileLogReader::applyPendingRewind()
{
    std::optional<LogCursor> target;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        if (m_state->inFlight.empty() && m_state->rewindTarget) {
            target = m_state->rewindTarget;
            m_state->rewindTarget.reset();
        }
    }

    if (target) {
        if (target->segmentId != m_currentSegmentId) {
            m_currentFd.reset();
            m_currentSegmentId = target->segmentId;
        }
        m_readOffset = std::max<std::uint64_t>(target->byteOffset, FileLogHeader::kEncodedSize);
        m_hasPosition = true;
    }
}

bool FileLogReader::openSegment(std::uint64_t segmentId, std::uint64_t offset, std::error_code& outError)
{
    if (!m_state->dirFd) {
        outError = std::make_error_code(std::errc::bad_file_descriptor);
        return false;
    }

    char nameBuf[32];
    FileLogFormat::formatSegmentFileName(nameBuf, segmentId);

    int openFlags = O_RDONLY;
#ifdef O_CLOEXEC
    openFlags |= O_CLOEXEC;
#endif
    Common::Io::UniqueFd fd(::openat(m_state->dirFd.get(), nameBuf, openFlags));
    if (!fd) {
        if (errno != ENOENT) {
            outError = std::error_code(errno, std::generic_category());
        }
        return false;
    }

    std::byte headerBuf[FileLogHeader::kEncodedSize];
    std::size_t bytesRead = 0;
    if (!preadExact(fd.get(), headerBuf, sizeof(headerBuf), 0, bytesRead, outError)) {
        return false;
    }
    if (bytesRead < FileLogHeader::kEncodedSize) {
        return false;
    }
    if (!FileLogHeader::decode(Common::Compat::span<const std::byte>(headerBuf, bytesRead))) {
        outError = std::make_error_code(std::errc::bad_message);
        return false;
    }

    m_currentFd = std::move(fd);
    m_currentSegmentId = segmentId;
    m_readOffset = std::max<std::uint64_t>(offset, FileLogHeader::kEncodedSize);
    m_hasPosition = true;

    std::lock_guard<std::mutex> lock(m_state->mutex);
    if (!m_state->hasCommittedCursor) {
        m_state->committedCursor = LogCursor { m_currentSegmentId, m_readOffset };
        m_state->hasCommittedCursor = true;
        (void)m_state->cursorStore.save(m_state->committedCursor);
    }
    return true;
}

bool FileLogReader::ensureOpenSegment(std::error_code& outError)
{
    if (m_currentFd) {
        return true;
    }

    const auto segments = FileLogFormat::listSegmentIds(m_state->dirFd.get());
    if (segments.empty()) {
        return false;
    }
    if (!m_hasPosition) {
        return openSegment(segments.front(), FileLogHeader::kEncodedSize, outError);
    }

    auto it = std::lower_bound(segments.begin(), segments.end(), m_currentSegmentId);
    if (it == segments.end()) {
        return false;
    }
    const std::uint64_t targetOffset = (*it == m_currentSegmentId) ? m_readOffset : FileLogHeader::kEncodedSize;
    return openSegment(*it, targetOffset, outError);
}

void FileLogReader::advancePastSealedSegment(std::uint64_t sealedSegmentId)
{
    m_currentFd.reset();
    m_currentSegmentId = sealedSegmentId + 1;
    m_readOffset = FileLogHeader::kEncodedSize;
    m_hasPosition = true;

    std::lock_guard<std::mutex> lock(m_state->mutex);
    if (sealedSegmentId > m_state->sealedThroughSegmentId) {
        m_state->sealedThroughSegmentId = sealedSegmentId;
    }
    m_state->advanceWatermarkLocked();
}

std::size_t FileLogReader::readBatch(
    Common::Compat::span<::Backend::IngressFrame> frames,
    ::Backend::StagedPoolWindow<64>& poolWindow,
    std::size_t& outPoolUsed,
    std::error_code& outError)
{
    outPoolUsed = 0;
    applyPendingRewind();

    std::size_t received = 0;
    const std::size_t poolBudget = poolWindow.stagedCount();
    std::vector<LogInFlightRecord> newInFlight;
    newInFlight.reserve(frames.size());

    const auto flushInFlight = [&]() {
        if (!newInFlight.empty()) {
            std::lock_guard<std::mutex> lock(m_state->mutex);
            for (const auto& rec : newInFlight) {
                m_state->inFlight.push_back(rec);
            }
            newInFlight.clear();
        }
    };

    while (received < frames.size()) {
        if (!ensureOpenSegment(outError)) {
            break;
        }

        struct stat st { };
        if (::fstat(m_currentFd.get(), &st) != 0) {
            outError = std::error_code(errno, std::generic_category());
            break;
        }
        const auto fileSize = static_cast<std::uint64_t>(st.st_size);
        if (fileSize < m_readOffset + LogRecordHeader::kEncodedSize) {
            if (hasNewerSegment()) {
                flushInFlight();
                advancePastSealedSegment(m_currentSegmentId);
                continue;
            }
            break;
        }

        const std::uint64_t available = fileSize - m_readOffset;
        auto chunk = std::make_shared<LogChunkBacking>();
        std::byte* chunkPtr = nullptr;
        std::size_t chunkCap = 0;
        bool claimedPoolSlot = false;

        if (outPoolUsed < poolBudget && available <= poolWindow[outPoolUsed].writable.size()) {
            auto& slot = poolWindow[outPoolUsed];
            chunkPtr = slot.writable.data();
            chunkCap = static_cast<std::size_t>(available);
            chunk->pool = poolWindow.pool();
            chunk->blockIndex = slot.blockIndex;
            chunk->hasPoolBlock = true;
            slot.pool = nullptr;
            slot.writable = { };
            ++outPoolUsed;
            claimedPoolSlot = true;
        } else {
            chunkCap = static_cast<std::size_t>(std::min<std::uint64_t>(available, kMaxBatchReadBytes));
            chunk->ownedBuffer.resize(chunkCap);
            chunkPtr = chunk->ownedBuffer.data();
        }
        (void)claimedPoolSlot;

        std::size_t bytesRead = 0;
        if (!preadExact(m_currentFd.get(), chunkPtr, chunkCap, m_readOffset, bytesRead, outError)) {
            break;
        }
        if (bytesRead < LogRecordHeader::kEncodedSize) {
            break;
        }

        std::size_t pos = 0;
        bool hitSealOrRoll = false;
        std::size_t decodedFromChunk = 0;

        while (received < frames.size() && (bytesRead - pos) >= LogRecordHeader::kEncodedSize) {
            const auto recHdr = LogRecordHeader::decode(
                Common::Compat::span<const std::byte>(chunkPtr + pos, LogRecordHeader::kEncodedSize));
            if (!recHdr) {
                break;
            }
            if (recHdr->isSealSentinel()) {
                flushInFlight();
                advancePastSealedSegment(m_currentSegmentId);
                hitSealOrRoll = true;
                break;
            }

            const std::uint64_t totalRecordBytes = LogRecordHeader::kEncodedSize + recHdr->length;
            if ((bytesRead - pos) < totalRecordBytes) {
                // Either an oversized single record (> chunkCap), a partial trailing record in our read window,
                // or a torn tail at EOF.
                const std::uint64_t recordEnd = m_readOffset + pos + totalRecordBytes;
                if (fileSize < recordEnd) {
                    if (hasNewerSegment()) {
                        flushInFlight();
                        advancePastSealedSegment(m_currentSegmentId);
                        hitSealOrRoll = true;
                    }
                    break;
                }

                // Complete record exists on disk but exceeds this chunk. If we already have frames,
                // return them and let the next readBatch() pick up this record cleanly.
                if (received > 0) {
                    break;
                }

                // Oversized single record (> kMaxBatchReadBytes): page-aligned mmap (zero heap allocation).
                const std::uint64_t payloadOffset = m_readOffset + pos + LogRecordHeader::kEncodedSize;
                auto bigChunk = std::make_shared<LogChunkBacking>();
                Common::Compat::span<const std::byte> bigSpan;

                if (recHdr->length > 0) {
                    const long rawPageSize = ::sysconf(_SC_PAGESIZE);
                    const auto pageSize = static_cast<std::uint64_t>(rawPageSize > 0 ? rawPageSize : 4096);
                    const std::uint64_t alignedOffset = (payloadOffset / pageSize) * pageSize;
                    const auto pageDelta = static_cast<std::size_t>(payloadOffset - alignedOffset);
                    const std::size_t mapLen = pageDelta + recHdr->length;

                    void* mapped = ::mmap(nullptr, mapLen, PROT_READ, MAP_PRIVATE,
                        m_currentFd.get(), static_cast<off_t>(alignedOffset));
                    if (mapped == MAP_FAILED) {
                        outError = std::error_code(errno, std::generic_category());
                        break;
                    }
                    bigChunk->mappedPtr = mapped;
                    bigChunk->mappedSize = mapLen;
                    bigSpan = Common::Compat::span<const std::byte>(
                        static_cast<const std::byte*>(mapped) + pageDelta, recHdr->length);
                }

                if (Common::Hash::crc32(bigSpan) != recHdr->crc32) {
                    if (hasNewerSegment()) {
                        flushInFlight();
                        advancePastSealedSegment(m_currentSegmentId);
                        hitSealOrRoll = true;
                    }
                    break;
                }

                auto ctxHandle = m_state->leasePool.acquire();
                if (!ctxHandle) {
                    outError = std::make_error_code(std::errc::not_enough_memory);
                    break;
                }
                auto* ctx = ctxHandle.release();
                const std::uint64_t seqId = m_nextSeqId++;
                ctx->state = m_state;
                ctx->chunk = std::move(bigChunk);
                ctx->seqId = seqId;

                newInFlight.push_back(LogInFlightRecord {
                    .seqId = seqId,
                    .segmentId = m_currentSegmentId,
                    .startOffset = m_readOffset + pos,
                    .endOffset = recordEnd,
                    .status = LogInFlightRecord::Status::Pending,
                });

                auto lease = ::Backend::Lease::make<
                    LogLeaseContext,
                    &settleLogLease,
                    &deleteLogLease,
                    &describeLogLease,
                    &settleLogLeaseBatch>(ctx);
                frames[received++].assign(bigSpan, std::move(lease), ::Backend::PayloadFormat::Enveloped);
                m_readOffset = recordEnd;
                ++decodedFromChunk;
                break;
            }

            const Common::Compat::span<const std::byte> payloadSpan(
                chunkPtr + pos + LogRecordHeader::kEncodedSize, recHdr->length);
            if (Common::Hash::crc32(payloadSpan) != recHdr->crc32) {
                if (hasNewerSegment()) {
                    flushInFlight();
                    advancePastSealedSegment(m_currentSegmentId);
                    hitSealOrRoll = true;
                }
                break;
            }

            auto ctxHandle = m_state->leasePool.acquire();
            if (!ctxHandle) {
                outError = std::make_error_code(std::errc::not_enough_memory);
                break;
            }
            auto* ctx = ctxHandle.release();
            const std::uint64_t seqId = m_nextSeqId++;
            ctx->state = m_state;
            ctx->chunk = chunk;
            ctx->seqId = seqId;

            const std::uint64_t recStart = m_readOffset + pos;
            const std::uint64_t recEnd = recStart + totalRecordBytes;
            newInFlight.push_back(LogInFlightRecord {
                .seqId = seqId,
                .segmentId = m_currentSegmentId,
                .startOffset = recStart,
                .endOffset = recEnd,
                .status = LogInFlightRecord::Status::Pending,
            });

            auto lease = ::Backend::Lease::make<
                LogLeaseContext,
                &settleLogLease,
                &deleteLogLease,
                &describeLogLease,
                &settleLogLeaseBatch>(ctx);
            frames[received++].assign(payloadSpan, std::move(lease), ::Backend::PayloadFormat::Enveloped);
            pos += static_cast<std::size_t>(totalRecordBytes);
            ++decodedFromChunk;
        }

        if (!hitSealOrRoll) {
            m_readOffset += pos;
        }
        if (outError || (!hitSealOrRoll && decodedFromChunk == 0)) {
            break;
        }
    }

    flushInFlight();
    return received;
}

} // namespace Proxy::Backend::File
