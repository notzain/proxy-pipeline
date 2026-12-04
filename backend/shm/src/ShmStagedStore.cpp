#include "ShmStagedStore.hpp"
#include "backend/message/EnvelopeView.hpp"
#include "common/compat/Time.hpp"
#include "common/io/MappedFile.hpp"
#include "common/io/UniqueFd.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fmt/core.h>
#include <memory>
#include <mutex>
#include <new>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>

namespace Proxy::Backend::Shm {

namespace {

    constexpr std::size_t MmapStageThresholdBytes = 2 * 1024 * 1024;
    constexpr std::size_t StagedPoolSize = 16;
    constexpr std::size_t InitialPoolPayloadBytes = 256 * 1024;
    constexpr std::size_t MaxPooledPayloadBytes = 4 * 1024 * 1024;

    std::filesystem::path defaultStagingDir()
    {
#if defined(__linux__)
        return "/dev/shm/proxy_stage";
#else
        return "/tmp/proxy_stage";
#endif
    }

    bool writeStagedViaWritev(
        int fd,
        const StagedFileHeader& hdr,
        std::size_t totalDataSize,
        Common::Compat::span<const Common::Compat::span<const std::byte>> segments) noexcept
    {
        std::array<iovec, 4> iov { };
        int iovCount = 0;
        iov[iovCount].iov_base = const_cast<StagedFileHeader*>(&hdr);
        iov[iovCount].iov_len = sizeof(hdr);
        ++iovCount;

        for (const auto& seg : segments) {
            if (!seg.empty()) {
                if (iovCount >= static_cast<int>(iov.size())) {
                    return false;
                }
                iov[iovCount].iov_base = const_cast<std::byte*>(seg.data());
                iov[iovCount].iov_len = seg.size();
                ++iovCount;
            }
        }

        const std::size_t totalExpected = sizeof(hdr) + totalDataSize;
        std::size_t totalWritten = 0;
        int iovIdx = 0;
        std::size_t iovOffset = 0;

        while (totalWritten < totalExpected) {
            std::array<iovec, 4> localIov { };
            int count = 0;
            for (int i = iovIdx; i < iovCount; ++i) {
                const std::size_t off = (i == iovIdx) ? iovOffset : 0;
                localIov[count].iov_base = static_cast<std::byte*>(iov[i].iov_base) + off;
                localIov[count].iov_len = iov[i].iov_len - off;
                ++count;
            }

            const ssize_t n = ::writev(fd, localIov.data(), count);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return false;
            }
            if (n == 0) {
                break;
            }
            totalWritten += static_cast<std::size_t>(n);
            std::size_t rem = static_cast<std::size_t>(n);
            while (rem > 0 && iovIdx < iovCount) {
                const std::size_t avail = iov[iovIdx].iov_len - iovOffset;
                if (rem < avail) {
                    iovOffset += rem;
                    rem = 0;
                } else {
                    rem -= avail;
                    ++iovIdx;
                    iovOffset = 0;
                }
            }
        }
        return totalWritten == totalExpected;
    }

    bool writeStagedViaMmap(
        int fd,
        const StagedFileHeader& hdr,
        std::size_t totalDataSize,
        Common::Compat::span<const Common::Compat::span<const std::byte>> segments) noexcept
    {
        const std::size_t totalSize = sizeof(StagedFileHeader) + totalDataSize;
        if (::ftruncate(fd, static_cast<off_t>(totalSize)) != 0) {
            return false;
        }
        void* mapped = ::mmap(nullptr, totalSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mapped == MAP_FAILED) {
            return false;
        }
        std::memcpy(mapped, &hdr, sizeof(hdr));
        std::size_t offset = sizeof(StagedFileHeader);
        for (const auto& seg : segments) {
            if (!seg.empty()) {
                std::memcpy(static_cast<std::byte*>(mapped) + offset, seg.data(), seg.size());
                offset += seg.size();
            }
        }
        ::munmap(mapped, totalSize);
        return true;
    }

    struct PooledStageSlot {
        std::string path;
        Common::Io::UniqueFd fd;
        void* mapped { nullptr };
        std::size_t mappedSize { 0 };

        StagedFileHeader* header() noexcept
        {
            return static_cast<StagedFileHeader*>(mapped);
        }
    };

    class StagedFilePool {
    public:
        ~StagedFilePool()
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            std::error_code ec;
            for (auto& slot : m_slots) {
                if (slot.mapped != nullptr && slot.mapped != MAP_FAILED) {
                    const bool idle = (slot.header()->refCount.load(std::memory_order_acquire) == 0);
                    ::munmap(slot.mapped, slot.mappedSize);
                    slot.mapped = nullptr;
                    if (idle && !slot.path.empty()) {
                        std::filesystem::remove(slot.path, ec);
                    }
                }
            }
        }

        bool tryAcquireAndWrite(
            const std::filesystem::path& dir,
            std::size_t totalDataSize,
            Common::Compat::span<const Common::Compat::span<const std::byte>> segments,
            std::uint64_t timestampNs,
            std::size_t maxSlotPayloadBytes,
            StagedWriteResult& outResult)
        {
            if (totalDataSize > MaxPooledPayloadBytes) {
                return false;
            }

            std::lock_guard<std::mutex> lock(m_mutex);
            for (std::size_t idx = 0; idx < StagedPoolSize; ++idx) {
                auto& slot = m_slots[idx];

                if (slot.mapped == nullptr) {
                    if (!initSlot(dir, idx, totalDataSize, maxSlotPayloadBytes, slot)) {
                        return false;
                    }
                } else {
                    std::uint32_t expected = 0;
                    if (!slot.header()->refCount.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
                        continue;
                    }
                    const std::size_t neededTotal = sizeof(StagedFileHeader) + totalDataSize;
                    if (neededTotal > slot.mappedSize && !growSlot(slot, neededTotal)) {
                        return false;
                    }
                }

                auto* hdr = slot.header();
                hdr->payloadSize = totalDataSize;
                hdr->timestampNs = timestampNs;
                std::size_t offset = sizeof(StagedFileHeader);
                for (const auto& seg : segments) {
                    if (!seg.empty()) {
                        std::memcpy(static_cast<std::byte*>(slot.mapped) + offset, seg.data(), seg.size());
                        offset += seg.size();
                    }
                }
                outResult.path = slot.path;
                outResult.pooledHeader = hdr;
                return true;
            }
            return false;
        }

    private:
        static bool mapPoolSlot(PooledStageSlot& slot, std::size_t totalSize, bool isNewFile)
        {
            if (::ftruncate(slot.fd.get(), static_cast<off_t>(totalSize)) != 0) {
                return false;
            }
            void* mapped = ::mmap(nullptr, totalSize, PROT_READ | PROT_WRITE, MAP_SHARED, slot.fd.get(), 0);
            if (mapped == MAP_FAILED) {
                return false;
            }
            if (isNewFile) {
                auto* hdr = new (mapped) StagedFileHeader { };
                hdr->flags = StagedFileHeader::FlagPooled;
                hdr->refCount.store(1, std::memory_order_release);
            } else {
                // Header already exists in the backing file with refCount == 1 from CAS;
                // avoid placement-new over a live atomic.
                auto* hdr = static_cast<StagedFileHeader*>(mapped);
                hdr->magic = StagedFileHeader::Magic;
                hdr->flags = StagedFileHeader::FlagPooled;
            }
            slot.mapped = mapped;
            slot.mappedSize = totalSize;
            return true;
        }

        static bool initSlot(
            const std::filesystem::path& dir,
            std::size_t idx,
            std::size_t payloadBytes,
            std::size_t maxSlotPayloadBytes,
            PooledStageSlot& slot)
        {
            const std::filesystem::path filePath = dir / fmt::format("shm_pool_{}_{:02}.bin", static_cast<unsigned long>(::getpid()), idx);
            const std::string pathStr = filePath.string();
            if (sizeof(StagedSlotHeader) + pathStr.size() + 1 > maxSlotPayloadBytes) {
                return false;
            }

            int openFlags = O_RDWR | O_CREAT | O_TRUNC;
#ifdef O_CLOEXEC
            openFlags |= O_CLOEXEC;
#endif
            Common::Io::UniqueFd fd(::open(pathStr.c_str(), openFlags, S_IRUSR | S_IWUSR));
            if (!fd.isValid()) {
                return false;
            }

            slot.path = pathStr;
            slot.fd = std::move(fd);
            const std::size_t totalSize = sizeof(StagedFileHeader) + std::max(payloadBytes, InitialPoolPayloadBytes);
            if (!mapPoolSlot(slot, totalSize, true)) {
                slot.fd.reset();
                slot.path.clear();
                std::error_code ec;
                std::filesystem::remove(filePath, ec);
                return false;
            }
            return true;
        }

        static bool growSlot(PooledStageSlot& slot, std::size_t newTotalSize)
        {
            ::munmap(slot.mapped, slot.mappedSize);
            slot.mapped = nullptr;
            slot.mappedSize = 0;

            if (!mapPoolSlot(slot, newTotalSize, false)) {
                slot.fd.reset();
                std::error_code ec;
                std::filesystem::remove(slot.path, ec);
                slot.path.clear();
                return false;
            }
            return true;
        }

        std::mutex m_mutex;
        std::array<PooledStageSlot, StagedPoolSize> m_slots { };
    };

    StagedFilePool& stagedFilePool()
    {
        static StagedFilePool pool;
        return pool;
    }

    void sweepStaleStagedFiles(const std::filesystem::path& dir) noexcept
    {
        std::error_code ec;
        const auto now = std::filesystem::file_time_type::clock::now();
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (ec || !entry.is_regular_file(ec)) {
                continue;
            }
            const auto name = entry.path().filename().string();
            if (name.rfind("shm_pool_", 0) != 0 && name.rfind("shm_stage_", 0) != 0) {
                continue;
            }
            const auto mtime = entry.last_write_time(ec);
            if (!ec && (now - mtime) > std::chrono::minutes(5)) {
                std::filesystem::remove(entry.path(), ec);
            }
        }
    }

    const std::filesystem::path& resolvedStagingDir()
    {
        static const std::filesystem::path dir = []() {
            auto d = defaultStagingDir();
            std::error_code ec;
            std::filesystem::create_directories(d, ec);
            sweepStaleStagedFiles(d);
            return d;
        }();

        // Periodically reap leaked staged files from crashed peers (at most once per 60s).
        static std::atomic<std::int64_t> lastSweepSec { 0 };
        const auto nowSec = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now().time_since_epoch())
                                .count();
        auto prev = lastSweepSec.load(std::memory_order_relaxed);
        if (nowSec - prev >= 60 && lastSweepSec.compare_exchange_strong(prev, nowSec, std::memory_order_relaxed)) {
            sweepStaleStagedFiles(dir);
        }

        return dir;
    }

    ::Backend::Lease makeStagedFileLease(
        std::string stagedPath,
        StagedFileHeader* header,
        const std::byte* payloadPtr,
        std::size_t payloadSize,
        std::size_t mappedSize,
        ::Backend::PayloadFormat format,
        std::shared_ptr<Common::Io::MappedFile> cachedMapping = { },
        ::Backend::Lease ringSlotLease = { }) noexcept
    {
        auto* ctx = new (std::nothrow) ShmStagedFileLease {
            std::move(stagedPath),
            header,
            payloadPtr,
            payloadSize,
            mappedSize,
            format,
            std::move(cachedMapping),
            std::move(ringSlotLease),
            false
        };
        if (!ctx) {
            return { };
        }
        return ::Backend::Lease::make<
            ShmStagedFileLease,
            &ShmStagedFileLease::settle,
            &ShmStagedFileLease::destroy,
            &ShmStagedFileLease::describe>(ctx);
    }

    bool resolveStagedPayloadSlice(
        const std::byte* mappedPtr,
        std::size_t mappedSize,
        ::Backend::PayloadFormat format,
        const std::byte*& outPayloadPtr,
        std::size_t& outPayloadSize) noexcept
    {
        if (format != ::Backend::PayloadFormat::Enveloped) {
            outPayloadPtr = mappedPtr;
            outPayloadSize = mappedSize;
            return true;
        }
        auto env = ::Backend::EnvelopeView::from(
            Common::Compat::span<const std::byte>(mappedPtr, mappedSize));
        if (!env) {
            return false;
        }
        const auto payload = env->payload();
        outPayloadPtr = payload.data();
        outPayloadSize = payload.size();
        return true;
    }

    std::shared_ptr<Common::Io::MappedFile> acquireCachedPooledMmap(
        const std::string& path,
        std::size_t minPayloadBytes)
    {
        static constexpr std::size_t MaxCachedConsumerMmaps = 64;
        static std::mutex cacheMutex;
        static std::unordered_map<std::string, std::shared_ptr<Common::Io::MappedFile>> cache;

        std::lock_guard<std::mutex> lock(cacheMutex);
        auto it = cache.find(path);
        if (it != cache.end() && it->second->size() >= minPayloadBytes) {
            return it->second;
        }

        auto mapped = Common::Io::MappedFile::openShared(path, sizeof(StagedFileHeader));
        if (!mapped || mapped->size() < minPayloadBytes) {
            return { };
        }

        if (it == cache.end() && cache.size() >= MaxCachedConsumerMmaps) {
            cache.erase(cache.begin());
        }
        auto entry = std::make_shared<Common::Io::MappedFile>(std::move(*mapped));
        cache[path] = entry;
        return entry;
    }

} // namespace

StagedPassthroughRef::StagedPassthroughRef(
    std::string_view path,
    std::size_t mappedSize,
    ::Backend::PayloadFormat format,
    StagedFileHeader* header) noexcept
    : m_path(path)
    , m_mappedSize(mappedSize)
    , m_format(format)
    , m_header(header)
{
}

StagedPassthroughRef::~StagedPassthroughRef() noexcept
{
    release();
}

StagedPassthroughRef::StagedPassthroughRef(StagedPassthroughRef&& other) noexcept
    : m_path(other.m_path)
    , m_mappedSize(other.m_mappedSize)
    , m_format(other.m_format)
    , m_header(std::exchange(other.m_header, nullptr))
{
}

StagedPassthroughRef& StagedPassthroughRef::operator=(StagedPassthroughRef&& other) noexcept
{
    if (this != &other) {
        release();
        m_path = other.m_path;
        m_mappedSize = other.m_mappedSize;
        m_format = other.m_format;
        m_header = std::exchange(other.m_header, nullptr);
    }
    return *this;
}

void StagedPassthroughRef::release() noexcept
{
    if (m_header == nullptr) {
        return;
    }
    const bool isPooled = (m_header->flags & StagedFileHeader::FlagPooled) != 0;
    if (m_header->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1 && !isPooled) {
        std::error_code ec;
        std::filesystem::remove(m_path, ec);
    }
    m_header = nullptr;
}

StagedWriteResult ShmStagedStore::stage(
    std::size_t totalDataSize,
    Common::Compat::span<const Common::Compat::span<const std::byte>> segments,
    std::uint64_t timestampNs,
    std::size_t maxSlotPayloadBytes)
{
    StagedWriteResult result;
    const std::uint64_t resolvedTs = (timestampNs != 0)
        ? timestampNs
        : Common::Compat::toEpochNs(Common::Compat::nowUtc());
    const auto& dir = resolvedStagingDir();

    if (stagedFilePool().tryAcquireAndWrite(dir, totalDataSize, segments, resolvedTs, maxSlotPayloadBytes, result)) {
        return result;
    }

    static std::atomic<std::uint64_t> nextId { 1 };
    const std::uint64_t id = nextId.fetch_add(1, std::memory_order_relaxed);
    const std::filesystem::path filePath = dir / fmt::format("shm_stage_{}_{:016x}.bin", static_cast<unsigned long>(::getpid()), id);
    std::string outPath = filePath.string();
    if (sizeof(StagedSlotHeader) + outPath.size() + 1 > maxSlotPayloadBytes) {
        PROXY_LOG_ERROR("SHM staged path exceeds slot capacity: '{}'", outPath);
        return { };
    }

    int openFlags = O_RDWR | O_CREAT | O_TRUNC;
#ifdef O_CLOEXEC
    openFlags |= O_CLOEXEC;
#endif
    Common::Io::UniqueFd fd(::open(outPath.c_str(), openFlags, S_IRUSR | S_IWUSR));
    if (!fd.isValid()) {
        PROXY_LOG_ERROR("Failed to open SHM staged file '{}': {}", outPath, std::strerror(errno));
        return { };
    }

    StagedFileHeader hdr { };
    hdr.payloadSize = totalDataSize;
    hdr.timestampNs = resolvedTs;

    const bool ok = (totalDataSize >= MmapStageThresholdBytes)
        ? writeStagedViaMmap(fd.get(), hdr, totalDataSize, segments)
        : writeStagedViaWritev(fd.get(), hdr, totalDataSize, segments);
    if (!ok) {
        PROXY_LOG_ERROR("Failed to write SHM staged file '{}': {}", outPath, std::strerror(errno));
        std::error_code ec;
        std::filesystem::remove(filePath, ec);
        return { };
    }

    result.path = std::move(outPath);
    result.pooledHeader = nullptr;
    return result;
}

void ShmStagedStore::abortStage(const StagedWriteResult& staged) noexcept
{
    if (staged.pooledHeader != nullptr) {
        staged.pooledHeader->refCount.store(0, std::memory_order_release);
    } else if (!staged.path.empty()) {
        std::error_code ec;
        std::filesystem::remove(staged.path, ec);
    }
}

std::size_t ShmStagedStore::openFrame(
    std::string stagedPath,
    std::size_t mappedSize,
    ::Backend::PayloadFormat format,
    ::Backend::IngressFrame& frame,
    ::Backend::Lease ringSlotLease)
{
    // Fast path for pooled staged files: reuse process-local cached MAP_SHARED mapping
    if (stagedPath.find("shm_pool_") != std::string::npos) {
        if (auto cached = acquireCachedPooledMmap(stagedPath, mappedSize)) {
            auto* fileHdr = reinterpret_cast<StagedFileHeader*>(cached->rawBase());
            const std::byte* mappedPtr = cached->span().data();
            const std::byte* actualPayloadPtr = nullptr;
            std::size_t actualPayloadSize = 0;
            if (fileHdr && fileHdr->magic == StagedFileHeader::Magic && fileHdr->payloadSize == mappedSize
                && resolveStagedPayloadSlice(mappedPtr, mappedSize, format, actualPayloadPtr, actualPayloadSize)) {
                auto lease = makeStagedFileLease(
                    std::move(stagedPath),
                    fileHdr,
                    actualPayloadPtr,
                    actualPayloadSize,
                    mappedSize,
                    format,
                    std::move(cached),
                    std::move(ringSlotLease));
                frame.assign(Common::Compat::span<const std::byte>(mappedPtr, mappedSize), std::move(lease), format);
                return mappedSize;
            }
        }
    }

    auto mapped = Common::Io::MappedFile::openShared(
        stagedPath,
        sizeof(StagedFileHeader),
        mappedSize);
    if (!mapped) {
        std::error_code ec;
        std::filesystem::remove(stagedPath, ec);
        return 0;
    }
    auto* fileHdr = reinterpret_cast<StagedFileHeader*>(mapped->rawBase());
    const std::byte* mappedPtr = mapped->span().data();
    const std::byte* actualPayloadPtr = nullptr;
    std::size_t actualPayloadSize = 0;
    if (!fileHdr || fileHdr->magic != StagedFileHeader::Magic || fileHdr->payloadSize != mappedSize
        || !resolveStagedPayloadSlice(mappedPtr, mappedSize, format, actualPayloadPtr, actualPayloadSize)) {
        mapped.reset();
        std::error_code ec;
        std::filesystem::remove(stagedPath, ec);
        return 0;
    }
    frame.assign(
        std::move(*mapped),
        makeStagedFileLease(
            std::move(stagedPath),
            fileHdr,
            actualPayloadPtr,
            actualPayloadSize,
            mappedSize,
            format,
            { },
            std::move(ringSlotLease)),
        format);
    return mappedSize;
}

bool ShmStagedStore::isStagedRef(const ::Backend::MessageView& message) noexcept
{
    auto lease = message.token();
    return lease && lease->tryAs<ShmStagedFileLease>() != nullptr;
}

StagedPassthroughRef ShmStagedStore::tryAcquirePassthrough(const ::Backend::MessageView& message) noexcept
{
    auto lease = message.token();
    if (!lease) {
        return { };
    }
    auto ctx = lease->tryAs<ShmStagedFileLease>();
    if (!ctx || ctx->header == nullptr
        || message.payload().data() != ctx->payloadPtr
        || message.payload().size() != ctx->payloadSize) {
        return { };
    }
    ctx->header->refCount.fetch_add(1, std::memory_order_acq_rel);
    return StagedPassthroughRef(ctx->path, ctx->mappedSize, ctx->format, ctx->header);
}

} // namespace Proxy::Backend::Shm
