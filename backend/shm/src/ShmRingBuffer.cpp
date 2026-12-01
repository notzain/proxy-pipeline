#include "backend/shm/ShmRingBuffer.hpp"
#include "ShmStagedFileLease.hpp"
#include "backend/message/EnvelopeView.hpp"
#include "common/compat/Time.hpp"
#include "common/diagnostics/RateLimitedLogging.hpp"
#include "common/io/MappedFile.hpp"
#include "common/io/UniqueFd.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fmt/core.h>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>
#include <unordered_map>

namespace Proxy::Backend::Shm {

namespace {

    struct StagedSlotHeader {
        std::uint64_t fileSize { 0 };
        std::uint16_t pathLength { 0 };
        std::uint8_t format { 0 };
        std::uint8_t reserved { 0 };
    };

    std::filesystem::path defaultStagingDir()
    {
#if defined(__linux__)
        return "/dev/shm/proxy_stage";
#else
        return "/tmp/proxy_stage";
#endif
    }

    constexpr std::size_t MmapStageThresholdBytes = 2 * 1024 * 1024;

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

    constexpr std::size_t StagedPoolSize = 16;
    constexpr std::size_t InitialPoolPayloadBytes = 256 * 1024;
    constexpr std::size_t MaxPooledPayloadBytes = 4 * 1024 * 1024;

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
            std::string& outPath,
            StagedFileHeader*& outHeader)
        {
            if (totalDataSize > MaxPooledPayloadBytes) {
                return false;
            }

            std::lock_guard<std::mutex> lock(m_mutex);
            for (std::size_t idx = 0; idx < StagedPoolSize; ++idx) {
                auto& slot = m_slots[idx];

                if (slot.mapped == nullptr) {
                    if (!initSlot(dir, idx, totalDataSize, slot)) {
                        return false;
                    }
                    // initSlot initializes refCount = 1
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
                outPath = slot.path;
                outHeader = hdr;
                return true;
            }
            return false;
        }

    private:
        static bool mapPoolSlot(PooledStageSlot& slot, std::size_t totalSize)
        {
            if (::ftruncate(slot.fd.get(), static_cast<off_t>(totalSize)) != 0) {
                return false;
            }
            void* mapped = ::mmap(nullptr, totalSize, PROT_READ | PROT_WRITE, MAP_SHARED, slot.fd.get(), 0);
            if (mapped == MAP_FAILED) {
                return false;
            }
            auto* hdr = new (mapped) StagedFileHeader { };
            hdr->flags = StagedFileHeader::FlagPooled;
            hdr->refCount.store(1, std::memory_order_release);
            slot.mapped = mapped;
            slot.mappedSize = totalSize;
            return true;
        }

        static bool initSlot(
            const std::filesystem::path& dir,
            std::size_t idx,
            std::size_t payloadBytes,
            PooledStageSlot& slot)
        {
            const std::filesystem::path filePath = dir / fmt::format("shm_pool_{}_{:02}.bin", static_cast<unsigned long>(::getpid()), idx);
            const std::string pathStr = filePath.string();
            if (sizeof(StagedSlotHeader) + pathStr.size() + 1 > ShmRingBuffer::MaxPayloadBytes) {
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
            if (!mapPoolSlot(slot, totalSize)) {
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

            if (!mapPoolSlot(slot, newTotalSize)) {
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

    bool stagePayloadToFile(
        std::size_t totalDataSize,
        Common::Compat::span<const Common::Compat::span<const std::byte>> segments,
        std::uint64_t timestampNs,
        std::string& outPath,
        StagedFileHeader*& outPooledHeader)
    {
        outPooledHeader = nullptr;
        const std::uint64_t resolvedTs = (timestampNs != 0)
            ? timestampNs
            : Common::Compat::toEpochNs(Common::Compat::nowUtc());
        static std::atomic<std::uint64_t> nextId { 1 };
        static const std::filesystem::path dir = []() {
            auto d = defaultStagingDir();
            std::error_code ec;
            std::filesystem::create_directories(d, ec);
            const auto now = std::filesystem::file_time_type::clock::now();
            for (const auto& entry : std::filesystem::directory_iterator(d, ec)) {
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
            return d;
        }();

        if (stagedFilePool().tryAcquireAndWrite(dir, totalDataSize, segments, resolvedTs, outPath, outPooledHeader)) {
            return true;
        }

        const std::uint64_t id = nextId.fetch_add(1, std::memory_order_relaxed);
        const std::filesystem::path filePath = dir / fmt::format("shm_stage_{}_{:016x}.bin", static_cast<unsigned long>(::getpid()), id);
        outPath = filePath.string();
        if (sizeof(StagedSlotHeader) + outPath.size() + 1 > ShmRingBuffer::MaxPayloadBytes) {
            PROXY_LOG_ERROR("SHM staged path exceeds slot capacity: '{}'", outPath);
            return false;
        }

        int openFlags = O_RDWR | O_CREAT | O_TRUNC;
#ifdef O_CLOEXEC
        openFlags |= O_CLOEXEC;
#endif
        Common::Io::UniqueFd fd(::open(outPath.c_str(), openFlags, S_IRUSR | S_IWUSR));
        if (!fd.isValid()) {
            PROXY_LOG_ERROR("Failed to open SHM staged file '{}': {}", outPath, std::strerror(errno));
            return false;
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
            return false;
        }
        return true;
    }

    ::Backend::Lease makeStagedFileLease(
        std::string stagedPath,
        StagedFileHeader* header,
        const std::byte* payloadPtr,
        std::size_t payloadSize,
        std::size_t mappedSize,
        ::Backend::PayloadFormat format,
        std::shared_ptr<Common::Io::MappedFile> cachedMapping = { }) noexcept
    {
        auto* ctx = new (std::nothrow) ShmStagedFileLease {
            std::move(stagedPath),
            header,
            payloadPtr,
            payloadSize,
            mappedSize,
            format,
            std::move(cachedMapping),
            false
        };
        if (!ctx) {
            return { };
        }
        return ::Backend::Lease(ctx, &ShmStagedFileLease::settle, &ShmStagedFileLease::destroy);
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

ShmRingBuffer::ShmRingBuffer(std::string path, std::size_t capacity)
    : m_path(std::move(path))
{
    if (capacity == 0 || (capacity & (capacity - 1)) != 0
        || capacity > std::numeric_limits<uint32_t>::max()) {
        PROXY_LOG_ERROR("Invalid shared memory capacity for '{filePath}'", m_path, capacity);
        return;
    }
    m_capacity = capacity;
    mapMemory(capacity);
}

ShmRingBuffer::~ShmRingBuffer()
{
    unmapMemory();
}

ShmRingBuffer::ShmRingBuffer(ShmRingBuffer&& other) noexcept
    : m_path(std::move(other.m_path))
    , m_fd(other.m_fd)
    , m_mappedMemory(other.m_mappedMemory)
    , m_mappedSize(other.m_mappedSize)
    , m_header(other.m_header)
    , m_slots(other.m_slots)
    , m_slab(other.m_slab)
    , m_capacity(other.m_capacity)
    , m_slotLeases(std::move(other.m_slotLeases))
    , m_corrupted(other.m_corrupted.load(std::memory_order_relaxed))
    , m_invalidSlotCount(other.m_invalidSlotCount.load(std::memory_order_relaxed))
{
    for (auto& lease : m_slotLeases) {
        lease.ring = this;
        lease.slab = &m_slab;
    }
    other.m_fd = -1;
    other.m_mappedMemory = nullptr;
    other.m_mappedSize = 0;
    other.m_header = nullptr;
    other.m_slots = nullptr;
    other.m_slab.detach();
    other.m_capacity = 0;
}

ShmRingBuffer& ShmRingBuffer::operator=(ShmRingBuffer&& other) noexcept
{
    if (this != &other) {
        unmapMemory();
        m_path = std::move(other.m_path);
        m_fd = other.m_fd;
        m_mappedMemory = other.m_mappedMemory;
        m_mappedSize = other.m_mappedSize;
        m_header = other.m_header;
        m_slots = other.m_slots;
        m_slab = other.m_slab;
        m_capacity = other.m_capacity;
        m_slotLeases = std::move(other.m_slotLeases);
        for (auto& lease : m_slotLeases) {
            lease.ring = this;
            lease.slab = &m_slab;
        }
        m_corrupted.store(other.m_corrupted.load(std::memory_order_relaxed), std::memory_order_relaxed);
        m_invalidSlotCount.store(other.m_invalidSlotCount.load(std::memory_order_relaxed), std::memory_order_relaxed);

        other.m_fd = -1;
        other.m_mappedMemory = nullptr;
        other.m_mappedSize = 0;
        other.m_header = nullptr;
        other.m_slots = nullptr;
        other.m_slab.detach();
        other.m_capacity = 0;
    }
    return *this;
}

bool ShmRingBuffer::isValid() const noexcept
{
    return m_mappedMemory != nullptr && m_header != nullptr && m_slots != nullptr
        && m_slab.isValid() && m_capacity != 0 && !m_corrupted.load(std::memory_order_relaxed);
}

namespace {

    struct FileLock {
        explicit FileLock(int descriptor)
            : fd(descriptor)
        {
        }
        ~FileLock() { unlock(); }
        void unlock()
        {
            if (fd >= 0) {
                ::flock(fd, LOCK_UN);
                fd = -1;
            }
        }
        int fd;
    };

    /**
     * @brief Byte-offset layout of the single memory-mapped SHM file.
     *
     * All four regions live contiguously in one file:
     *   [ ShmHeader | ShmSlot[capacity] | slab next-links[slabCapacity] | slab blocks[slabCapacity] ]
     */
    struct ShmRegionLayout {
        std::size_t slotsOffset { 0 };
        std::size_t slabNextOffset { 0 };
        std::size_t slabStorageOffset { 0 };
        std::size_t totalBytes { 0 };

        static ShmRegionLayout compute(
            std::size_t ringCapacity,
            std::size_t slabCapacity,
            std::size_t slabBlockSize) noexcept
        {
            ShmRegionLayout layout;
            layout.slotsOffset = sizeof(ShmHeader);
            layout.slabNextOffset = layout.slotsOffset + ringCapacity * sizeof(ShmSlot);
            const std::size_t slabNextBytes = slabCapacity * sizeof(std::atomic<std::uint32_t>);
            layout.slabStorageOffset = (layout.slabNextOffset + slabNextBytes + 63U) & ~std::size_t { 63U };
            layout.totalBytes = layout.slabStorageOffset + slabCapacity * slabBlockSize;
            return layout;
        }
    };

    int openAndLockShmFile(const std::string& path)
    {
        int openFlags = O_RDWR | O_CREAT;
#ifdef O_CLOEXEC
        openFlags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
        openFlags |= O_NOFOLLOW;
#endif

        const int fd = ::open(path.c_str(), openFlags, S_IRUSR | S_IWUSR);
        if (fd < 0) {
            PROXY_LOG_ERROR("Failed to open shared memory file '{filePath}': {errorMessage}", path, std::strerror(errno));
            return -1;
        }
        if (::flock(fd, LOCK_EX) != 0) {
            PROXY_LOG_ERROR("Failed to lock shared memory file '{filePath}': {errorMessage}", path, std::strerror(errno));
            ::close(fd);
            return -1;
        }
        return fd;
    }

    bool prepareShmFileSize(int fd, const std::string& path, std::size_t totalBytes, bool& outIsNewlyCreated)
    {
        struct stat st { };
        if (::fstat(fd, &st) != 0) {
            PROXY_LOG_ERROR("Failed to inspect shared memory file '{filePath}': {errorMessage}", path, std::strerror(errno));
            return false;
        }
        if (!S_ISREG(st.st_mode) || st.st_uid != ::geteuid()) {
            PROXY_LOG_ERROR("Shared memory path '{filePath}' is not a regular file owned by this user", path);
            return false;
        }
        if (::fchmod(fd, S_IRUSR | S_IWUSR) != 0) {
            PROXY_LOG_ERROR("Failed to restrict permissions on '{filePath}': {errorMessage}", path, std::strerror(errno));
            return false;
        }

        outIsNewlyCreated = (st.st_size == 0);
        if (outIsNewlyCreated) {
            if (::ftruncate(fd, static_cast<off_t>(totalBytes)) != 0) {
                PROXY_LOG_ERROR("Failed to truncate shared memory file '{filePath}': {errorMessage}",
                    path, std::strerror(errno), totalBytes);
                return false;
            }
            return true;
        }
        if (st.st_size < 0 || static_cast<std::uintmax_t>(st.st_size) != totalBytes) {
            PROXY_LOG_ERROR("Shared memory file '{filePath}' has an incompatible size", path);
            return false;
        }
        return true;
    }

} // namespace

void ShmRingBuffer::mapMemory(std::size_t capacity)
{
    unmapMemory();

    if (capacity > (std::numeric_limits<std::size_t>::max() - sizeof(ShmHeader)) / sizeof(ShmSlot)) {
        PROXY_LOG_ERROR("Shared memory capacity overflows mapping size for '{filePath}'", m_path, capacity);
        return;
    }

    const std::size_t slabCapacity = computeSlabCapacity(capacity);
    const auto layout = ShmRegionLayout::compute(capacity, slabCapacity, DefaultSlabBlockSize);
    if (layout.totalBytes > static_cast<std::size_t>(std::numeric_limits<off_t>::max())) {
        PROXY_LOG_ERROR("Shared memory mapping size unsupported for '{filePath}'", m_path, layout.totalBytes);
        return;
    }

    m_fd = openAndLockShmFile(m_path);
    if (m_fd < 0) {
        return;
    }

    FileLock fileLock { m_fd };
    struct MapRollbackGuard {
        ShmRingBuffer& ring;
        FileLock& lock;
        bool committed { false };

        ~MapRollbackGuard()
        {
            if (!committed) {
                lock.unlock();
                ring.unmapMemory();
            }
        }
    } rollback { *this, fileLock };

    bool isNewlyCreated = false;
    if (!prepareShmFileSize(m_fd, m_path, layout.totalBytes, isNewlyCreated)) {
        return;
    }

    m_mappedMemory = ::mmap(nullptr, layout.totalBytes, PROT_READ | PROT_WRITE, MAP_SHARED, m_fd, 0);
    if (m_mappedMemory == MAP_FAILED) {
        PROXY_LOG_ERROR("Failed to mmap shared memory file '{filePath}': {errorMessage}", m_path, std::strerror(errno));
        m_mappedMemory = nullptr;
        return;
    }

    m_mappedSize = layout.totalBytes;
    auto* baseBytes = static_cast<std::byte*>(m_mappedMemory);

    // Slice the single mmap'd file into its four contiguous regions; ShmRingBuffer owns
    // the mapping while m_slab holds non-owning pointers into the trailing slab region.
    m_header = reinterpret_cast<ShmHeader*>(baseBytes);
    m_slots = reinterpret_cast<ShmSlot*>(baseBytes + layout.slotsOffset);
    m_slab.attach(
        &m_header->slabHead,
        reinterpret_cast<std::atomic<std::uint32_t>*>(baseBytes + layout.slabNextOffset),
        baseBytes + layout.slabStorageOffset,
        slabCapacity,
        DefaultSlabBlockSize);

    if (!initializeOrValidateHeader(capacity, isNewlyCreated)) {
        return;
    }

    m_slotLeases.resize(capacity);
    for (std::size_t i = 0; i < capacity; ++i) {
        m_slotLeases[i].ring = this;
        m_slotLeases[i].slab = &m_slab;
        m_slotLeases[i].slot = &m_slots[i];
        m_slotLeases[i].slabIndex = ShmSlotLease::InvalidSlabIndex;
    }
    rollback.committed = true;
}

bool ShmRingBuffer::initializeOrValidateHeader(std::size_t capacity, bool isNewlyCreated)
{
    if (isNewlyCreated) {
        m_header->version = ShmHeader::Version;
        m_header->capacity = static_cast<uint32_t>(capacity);
        m_header->slotPayloadSize = static_cast<uint32_t>(MaxPayloadBytes);
        m_header->slabCapacity = static_cast<uint32_t>(computeSlabCapacity(capacity));
        m_header->slabBlockSize = static_cast<uint32_t>(DefaultSlabBlockSize);
        m_header->writeIndex.store(0, std::memory_order_release);
        m_header->readIndex.store(0, std::memory_order_release);
        m_header->notFullWaiters.store(0, std::memory_order_release);
        m_header->notEmptyWaiters.store(0, std::memory_order_release);

        for (uint32_t i = 0; i < capacity; ++i) {
            m_slots[i].sequence.store(i, std::memory_order_release);
            m_slots[i].length = 0;
            m_slots[i].flags = ShmSlot::FlagInline;
        }

        m_slab.reset();
        ShmSignaler::init(&m_header->notEmptySync);
        ShmSignaler::init(&m_header->notFullSync);
        std::atomic_thread_fence(std::memory_order_release);
        m_header->magic = ShmHeader::Magic;
        return true;
    }

    if (m_header->magic != ShmHeader::Magic
        || m_header->version != ShmHeader::Version
        || m_header->capacity != capacity
        || m_header->capacity == 0
        || (m_header->capacity & (m_header->capacity - 1)) != 0
        || m_header->slotPayloadSize != MaxPayloadBytes
        || m_header->slabCapacity != computeSlabCapacity(capacity)
        || m_header->slabBlockSize != DefaultSlabBlockSize) {
        PROXY_LOG_ERROR("Shared memory file '{filePath}' has an incompatible header", m_path);
        return false;
    }
    return true;
}

void ShmRingBuffer::unmapMemory()
{
    m_slab.detach();
    if (m_mappedMemory != nullptr && m_mappedMemory != MAP_FAILED) {
        ::munmap(m_mappedMemory, m_mappedSize);
        m_mappedMemory = nullptr;
    }
    m_mappedSize = 0;
    if (m_fd >= 0) {
        ::close(m_fd);
        m_fd = -1;
    }
    m_header = nullptr;
    m_slots = nullptr;
}

bool ShmRingBuffer::push(
    Common::Compat::span<const std::byte> message,
    bool* wasEmpty,
    ::Backend::PayloadFormat format,
    std::uint64_t timestampNs)
{
    const std::array<Common::Compat::span<const std::byte>, 1> segments { message };
    return pushSegments(segments, message.size(), wasEmpty, format, timestampNs);
}

bool ShmRingBuffer::pushEnveloped(
    std::uint8_t version,
    ::Backend::ProtocolId protocol,
    std::uint64_t timestampNs,
    Common::Compat::span<const std::byte> metadata,
    Common::Compat::span<const std::byte> payload,
    bool* wasEmpty)
{
    if (metadata.size() > std::numeric_limits<std::uint16_t>::max()) {
        return false;
    }
    std::array<std::byte, sizeof(::Backend::EnvelopeHeader)> hdrBytes { };
    const auto ts = Common::Compat::fromEpochNs(timestampNs);
    if (::Backend::writeEnvelopeHeader(
            hdrBytes,
            protocol,
            static_cast<std::uint16_t>(metadata.size()),
            static_cast<std::uint64_t>(payload.size()),
            ts)
        == 0) {
        return false;
    }
    hdrBytes[2] = static_cast<std::byte>(version);

    const std::array<Common::Compat::span<const std::byte>, 3> segments { hdrBytes, metadata, payload };
    const std::size_t totalBytes = hdrBytes.size() + metadata.size() + payload.size();
    return pushSegments(segments, totalBytes, wasEmpty, ::Backend::PayloadFormat::Enveloped, timestampNs);
}

bool ShmRingBuffer::pushSegments(
    Common::Compat::span<const Common::Compat::span<const std::byte>> segments,
    std::size_t totalBytes,
    bool* wasEmpty,
    ::Backend::PayloadFormat format,
    std::uint64_t timestampNs)
{
    if (!isValid()) {
        return false;
    }

    // Tier 1 (<= 1976 B): inline in ring slot.
    // Tier 2 (<= slab blockSize): out-of-band ShmSlabAllocator block.
    // Tier 3 (> slab blockSize): out-of-band staged file mapped via MappedFileFrameBacking.
    const bool isStaged = (totalBytes > m_slab.blockSize());
    const bool isIndirect = (!isStaged && totalBytes > MaxPayloadBytes);
    std::uint32_t slabIdx = ShmSlabAllocator::InvalidIndex;
    std::string stagedPath;
    StagedFileHeader* pooledHeader = nullptr;

    if (isIndirect) {
        slabIdx = m_slab.acquire();
        if (slabIdx == ShmSlabAllocator::InvalidIndex) {
            return false;
        }
        std::size_t offset = 0;
        std::byte* dst = m_slab.blockData(slabIdx);
        for (const auto& seg : segments) {
            if (!seg.empty()) {
                std::memcpy(dst + offset, seg.data(), seg.size());
                offset += seg.size();
            }
        }
    } else if (isStaged) {
        if (!stagePayloadToFile(totalBytes, segments, timestampNs, stagedPath, pooledHeader)) {
            return false;
        }
    }

    const uint64_t mask = m_capacity - 1;
    uint64_t pos = m_header->writeIndex.load(std::memory_order_relaxed);

    while (true) {
        ShmSlot& slot = m_slots[pos & mask];
        const uint64_t seq = slot.sequence.load(std::memory_order_acquire);
        const int64_t diff = static_cast<int64_t>(seq) - static_cast<int64_t>(pos);

        if (diff == 0) {
            if (m_header->writeIndex.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
                if (wasEmpty) {
                    const uint64_t r = m_header->readIndex.load(std::memory_order_relaxed);
                    *wasEmpty = (pos == r);
                }
                if (isStaged) {
                    slot.flags = ShmSlot::FlagStagedFile;
                    StagedSlotHeader hdr { };
                    hdr.fileSize = totalBytes;
                    hdr.pathLength = static_cast<std::uint16_t>(stagedPath.size());
                    hdr.format = static_cast<std::uint8_t>(format);
                    slot.length = static_cast<uint32_t>(sizeof(StagedSlotHeader) + stagedPath.size() + 1);
                    std::memcpy(slot.payload, &hdr, sizeof(hdr));
                    std::memcpy(slot.payload + sizeof(hdr), stagedPath.data(), stagedPath.size());
                    slot.payload[sizeof(hdr) + stagedPath.size()] = '\0';
                } else if (isIndirect) {
                    slot.length = static_cast<uint32_t>(totalBytes);
                    slot.flags = ShmSlot::FlagIndirect;
                    std::memcpy(slot.payload, &slabIdx, sizeof(slabIdx));
                } else {
                    slot.length = static_cast<uint32_t>(totalBytes);
                    slot.flags = ShmSlot::FlagInline;
                    std::size_t offset = 0;
                    for (const auto& seg : segments) {
                        if (!seg.empty()) {
                            std::memcpy(slot.payload + offset, seg.data(), seg.size());
                            offset += seg.size();
                        }
                    }
                }
                slot.sequence.store(pos + 1, std::memory_order_release);
                return true;
            }
        } else if (diff < 0) {
            if (isIndirect) {
                m_slab.release(slabIdx);
            } else if (isStaged) {
                if (pooledHeader != nullptr) {
                    pooledHeader->refCount.store(0, std::memory_order_release);
                } else {
                    std::error_code ec;
                    std::filesystem::remove(stagedPath, ec);
                }
            }
            return false;
        } else {
            pos = m_header->writeIndex.load(std::memory_order_relaxed);
        }
    }
}

bool ShmRingBuffer::pushStagedRef(
    std::string_view stagedPath,
    std::size_t payloadSize,
    bool* wasEmpty,
    ::Backend::PayloadFormat format)
{
    if (!isValid() || stagedPath.empty()
        || sizeof(StagedSlotHeader) + stagedPath.size() + 1 > MaxPayloadBytes) {
        return false;
    }

    const uint64_t mask = m_capacity - 1;
    uint64_t pos = m_header->writeIndex.load(std::memory_order_relaxed);

    while (true) {
        ShmSlot& slot = m_slots[pos & mask];
        const uint64_t seq = slot.sequence.load(std::memory_order_acquire);
        const int64_t diff = static_cast<int64_t>(seq) - static_cast<int64_t>(pos);

        if (diff == 0) {
            if (m_header->writeIndex.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
                if (wasEmpty) {
                    const uint64_t r = m_header->readIndex.load(std::memory_order_relaxed);
                    *wasEmpty = (pos == r);
                }
                slot.flags = ShmSlot::FlagStagedFile;
                StagedSlotHeader hdr { };
                hdr.fileSize = payloadSize;
                hdr.pathLength = static_cast<std::uint16_t>(stagedPath.size());
                hdr.format = static_cast<std::uint8_t>(format);
                slot.length = static_cast<uint32_t>(sizeof(StagedSlotHeader) + stagedPath.size() + 1);
                std::memcpy(slot.payload, &hdr, sizeof(hdr));
                std::memcpy(slot.payload + sizeof(hdr), stagedPath.data(), stagedPath.size());
                slot.payload[sizeof(hdr) + stagedPath.size()] = '\0';
                slot.sequence.store(pos + 1, std::memory_order_release);
                return true;
            }
        } else if (diff < 0) {
            return false;
        } else {
            pos = m_header->writeIndex.load(std::memory_order_relaxed);
        }
    }
}

std::size_t ShmRingBuffer::pushBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages, bool* wasEmpty)
{
    if (!isValid() || messages.empty()) {
        return 0;
    }

    const uint64_t mask = m_capacity - 1;
    std::size_t total = 0;

    while (total < messages.size()) {
        // Oversized (> MaxPayloadBytes) messages need indirect slab or staged file setup; handle via push().
        if (messages[total].size() > MaxPayloadBytes) {
            bool slotWasEmpty = false;
            if (!push(messages[total], &slotWasEmpty)) {
                break;
            }
            if (total == 0 && wasEmpty) {
                *wasEmpty = slotWasEmpty;
            }
            ++total;
            continue;
        }

        // Count how many consecutive messages fit inline (clamped to ring capacity).
        std::size_t inlineRun = 0;
        const std::size_t maxRun = std::min(messages.size() - total, m_capacity);
        while (inlineRun < maxRun && messages[total + inlineRun].size() <= MaxPayloadBytes) {
            ++inlineRun;
        }

        // Claim up to inlineRun contiguous free slots in a single atomic CAS on writeIndex.
        uint64_t pos = m_header->writeIndex.load(std::memory_order_relaxed);
        std::size_t claimed = 0;
        while (true) {
            std::size_t avail = 0;
            bool raced = false;
            while (avail < inlineRun) {
                const uint64_t seq = m_slots[(pos + avail) & mask].sequence.load(std::memory_order_acquire);
                const int64_t diff = static_cast<int64_t>(seq) - static_cast<int64_t>(pos + avail);
                if (diff == 0) {
                    ++avail;
                } else if (diff < 0) {
                    break;
                } else {
                    raced = true;
                    break;
                }
            }
            if (raced) {
                pos = m_header->writeIndex.load(std::memory_order_relaxed);
                continue;
            }
            if (avail == 0) {
                break;
            }
            if (m_header->writeIndex.compare_exchange_weak(pos, pos + avail, std::memory_order_relaxed)) {
                claimed = avail;
                break;
            }
        }

        if (claimed == 0) {
            break;
        }

        if (total == 0 && wasEmpty) {
            const uint64_t r = m_header->readIndex.load(std::memory_order_relaxed);
            *wasEmpty = (pos == r);
        }

        for (std::size_t k = 0; k < claimed; ++k) {
            ShmSlot& slot = m_slots[(pos + k) & mask];
            const auto& msg = messages[total + k];
            slot.length = static_cast<uint32_t>(msg.size());
            slot.flags = ShmSlot::FlagInline;
            if (!msg.empty()) {
                std::memcpy(slot.payload, msg.data(), msg.size());
            }
            slot.sequence.store(pos + k + 1, std::memory_order_release);
        }
        total += claimed;
    }
    return total;
}

void ShmRingBuffer::releaseSlot(ShmSlot& slot, std::uint64_t releaseSequence, bool notifyNotFull) noexcept
{
    slot.sequence.store(releaseSequence, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (isValid() && (notifyNotFull || m_header->notFullWaiters.load(std::memory_order_relaxed) > 0)) {
        ShmSignaler::notifyOne(notFullSync());
    }
}

bool ShmRingBuffer::validateClaimedSlot(ShmSlot& slot, std::uint64_t pos, bool wasFull)
{
    const std::size_t length = slot.length;
    const char* errorMsg = nullptr;
    std::size_t errorValue = length;
    std::size_t errorLimit = 0;

    switch (slot.flags) {
    case ShmSlot::FlagInline:
        if (length <= MaxPayloadBytes) {
            return true;
        }
        errorMsg = "shared-memory slot length exceeds slot capacity";
        errorLimit = MaxPayloadBytes;
        break;
    case ShmSlot::FlagIndirect: {
        std::uint32_t slabIdx = ShmSlabAllocator::InvalidIndex;
        std::memcpy(&slabIdx, slot.payload, sizeof(slabIdx));
        if (length <= m_slab.blockSize() && slabIdx < m_slab.capacity()) {
            return true;
        }
        errorMsg = "shared-memory indirect slab descriptor is invalid";
        errorLimit = m_slab.blockSize();
        break;
    }
    case ShmSlot::FlagStagedFile:
        if (length >= sizeof(StagedSlotHeader)) {
            StagedSlotHeader hdr { };
            std::memcpy(&hdr, slot.payload, sizeof(hdr));
            if (hdr.pathLength > 0
                && sizeof(StagedSlotHeader) + hdr.pathLength + 1 <= sizeof(slot.payload)
                && slot.payload[sizeof(StagedSlotHeader) + hdr.pathLength] == '\0') {
                return true;
            }
        }
        errorMsg = "shared-memory staged file descriptor is invalid";
        errorLimit = sizeof(slot.payload);
        break;
    default:
        errorMsg = "shared-memory slot has unknown flags";
        errorValue = slot.flags;
        errorLimit = ShmSlot::FlagStagedFile;
        break;
    }

    releaseSlot(slot, pos + m_capacity, wasFull);
    m_corrupted.store(true, std::memory_order_relaxed);
    logInvalidSlot(errorMsg, errorValue, errorLimit);
    return false;
}

const std::byte* ShmRingBuffer::resolveSlotPayload(const ShmSlot& slot, std::uint32_t& outSlabIdx) const noexcept
{
    if (slot.flags == ShmSlot::FlagIndirect) {
        std::memcpy(&outSlabIdx, slot.payload, sizeof(outSlabIdx));
        return m_slab.blockData(outSlabIdx);
    }
    outSlabIdx = ShmSlabAllocator::InvalidIndex;
    return reinterpret_cast<const std::byte*>(slot.payload);
}

ShmSlot* ShmRingBuffer::claimNextReadSlot(std::uint64_t& outPos, std::size_t& outSlotIdx, bool& outWasFull) noexcept
{
    if (!isValid()) {
        return nullptr;
    }

    const uint64_t mask = m_capacity - 1;
    uint64_t pos = m_header->readIndex.load(std::memory_order_relaxed);

    while (true) {
        const std::size_t slotIdx = static_cast<std::size_t>(pos & mask);
        ShmSlot& slot = m_slots[slotIdx];
        const uint64_t seq = slot.sequence.load(std::memory_order_acquire);
        const int64_t diff = static_cast<int64_t>(seq) - static_cast<int64_t>(pos + 1);

        if (diff == 0) {
            if (m_header->readIndex.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
                const uint64_t w = m_header->writeIndex.load(std::memory_order_relaxed);
                outWasFull = (w - pos >= m_capacity);
                outPos = pos;
                outSlotIdx = slotIdx;
                return validateClaimedSlot(slot, pos, outWasFull) ? &slot : nullptr;
            }
        } else if (diff < 0) {
            return nullptr;
        } else {
            pos = m_header->readIndex.load(std::memory_order_relaxed);
        }
    }
}

std::size_t ShmRingBuffer::populateFrameFromClaimedSlot(
    ShmSlot& shmSlot,
    std::uint64_t pos,
    std::size_t slotIdx,
    bool slotWasFull,
    ::Backend::IngressFrame& frame)
{
    switch (shmSlot.flags) {
    case ShmSlot::FlagInline:
    case ShmSlot::FlagIndirect: {
        const std::size_t length = shmSlot.length;
        auto& slotLease = m_slotLeases[slotIdx];
        slotLease.releaseSequence = pos + m_capacity;
        slotLease.notifyNotFull = slotWasFull;

        const std::byte* payloadPtr = resolveSlotPayload(shmSlot, slotLease.slabIndex);
        Common::Compat::span<const std::byte> payloadView(payloadPtr, length);
        frame.assign(payloadView, ::Backend::Lease(&slotLease, &ShmSlotLease::settle), ::Backend::PayloadFormat::Enveloped);
        return length;
    }
    case ShmSlot::FlagStagedFile: {
        StagedSlotHeader hdr { };
        std::memcpy(&hdr, shmSlot.payload, sizeof(hdr));
        std::string stagedPath(
            reinterpret_cast<const char*>(shmSlot.payload + sizeof(StagedSlotHeader)),
            hdr.pathLength);
        releaseSlot(shmSlot, pos + m_capacity, slotWasFull);

        const std::size_t mappedSize = static_cast<std::size_t>(hdr.fileSize);
        const auto format = static_cast<::Backend::PayloadFormat>(hdr.format);

        // Fast path for pooled staged files: reuse process-local cached MAP_SHARED mapping
        if (stagedPath.find("shm_pool_") != std::string::npos) {
            if (auto cached = acquireCachedPooledMmap(stagedPath, mappedSize)) {
                auto* fileHdr = reinterpret_cast<StagedFileHeader*>(cached->rawBase());
                const std::byte* mappedPtr = cached->span().data();
                const std::byte* actualPayloadPtr = nullptr;
                std::size_t actualPayloadSize = 0;
                if (fileHdr && fileHdr->magic == StagedFileHeader::Magic && fileHdr->payloadSize == hdr.fileSize
                    && resolveStagedPayloadSlice(mappedPtr, mappedSize, format, actualPayloadPtr, actualPayloadSize)) {
                    auto lease = makeStagedFileLease(
                        std::move(stagedPath),
                        fileHdr,
                        actualPayloadPtr,
                        actualPayloadSize,
                        mappedSize,
                        format,
                        cached);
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
        if (!fileHdr || fileHdr->magic != StagedFileHeader::Magic || fileHdr->payloadSize != hdr.fileSize
            || !resolveStagedPayloadSlice(mappedPtr, mappedSize, format, actualPayloadPtr, actualPayloadSize)) {
            mapped.reset();
            std::error_code ec;
            std::filesystem::remove(stagedPath, ec);
            return 0;
        }
        frame.assign(
            std::move(*mapped),
            makeStagedFileLease(std::move(stagedPath), fileHdr, actualPayloadPtr, actualPayloadSize, mappedSize, format),
            format);
        return mappedSize;
    }
    default:
        releaseSlot(shmSlot, pos + m_capacity, slotWasFull);
        return 0;
    }
}

std::size_t ShmRingBuffer::popFrame(::Backend::IngressFrame& frame, bool* wasFull)
{
    frame.reset();
    std::uint64_t pos = 0;
    std::size_t slotIdx = 0;
    bool slotWasFull = false;

    ShmSlot* shmSlot = claimNextReadSlot(pos, slotIdx, slotWasFull);
    if (!shmSlot) {
        return 0;
    }
    if (wasFull) {
        *wasFull = slotWasFull;
    }

    return populateFrameFromClaimedSlot(*shmSlot, pos, slotIdx, slotWasFull, frame);
}

std::size_t ShmRingBuffer::popBatch(
    Common::Compat::span<::Backend::IngressFrame> frames,
    bool* wasFull)
{
    if (!isValid() || frames.empty()) {
        return 0;
    }

    const uint64_t mask = m_capacity - 1;
    const std::size_t maxCount = std::min(frames.size(), m_capacity);

    // Reserve up to maxCount contiguous ready slots in a single atomic CAS on readIndex.
    uint64_t pos = m_header->readIndex.load(std::memory_order_relaxed);
    std::size_t claimed = 0;
    while (true) {
        std::size_t avail = 0;
        bool raced = false;
        while (avail < maxCount) {
            const uint64_t seq = m_slots[(pos + avail) & mask].sequence.load(std::memory_order_acquire);
            const int64_t diff = static_cast<int64_t>(seq) - static_cast<int64_t>(pos + avail + 1);
            if (diff == 0) {
                ++avail;
            } else if (diff < 0) {
                break;
            } else {
                raced = true;
                break;
            }
        }
        if (raced) {
            pos = m_header->readIndex.load(std::memory_order_relaxed);
            continue;
        }
        if (avail == 0) {
            return 0;
        }
        if (m_header->readIndex.compare_exchange_weak(pos, pos + avail, std::memory_order_relaxed)) {
            claimed = avail;
            break;
        }
    }

    const uint64_t w = m_header->writeIndex.load(std::memory_order_relaxed);
    const bool firstWasFull = (w - pos >= m_capacity);
    if (wasFull) {
        *wasFull = firstWasFull;
    }

    std::size_t outCount = 0;
    for (std::size_t k = 0; k < claimed; ++k) {
        const uint64_t slotPos = pos + k;
        const std::size_t slotIdx = static_cast<std::size_t>(slotPos & mask);
        ShmSlot& shmSlot = m_slots[slotIdx];
        const bool slotWasFull = (w - slotPos >= m_capacity);
        if (!validateClaimedSlot(shmSlot, slotPos, slotWasFull)) {
            continue;
        }
        frames[outCount].reset();
        if (populateFrameFromClaimedSlot(shmSlot, slotPos, slotIdx, slotWasFull, frames[outCount]) > 0) {
            ++outCount;
        }
    }
    return outCount;
}

std::size_t ShmRingBuffer::size() const noexcept
{
    if (!isValid()) {
        return 0;
    }
    const uint64_t w = m_header->writeIndex.load(std::memory_order_relaxed);
    const uint64_t r = m_header->readIndex.load(std::memory_order_relaxed);
    return (w >= r && w - r <= m_capacity) ? static_cast<std::size_t>(w - r) : 0;
}

bool ShmRingBuffer::empty() const noexcept
{
    return size() == 0;
}

bool ShmRingBuffer::full() const noexcept
{
    if (!isValid()) {
        return true;
    }
    return size() >= m_capacity;
}

void ShmRingBuffer::reset()
{
    if (isValid()) {
        m_header->writeIndex.store(0, std::memory_order_release);
        m_header->readIndex.store(0, std::memory_order_release);
        for (uint32_t i = 0; i < m_capacity; ++i) {
            m_slots[i].sequence.store(i, std::memory_order_release);
            m_slots[i].length = 0;
            m_slots[i].flags = ShmSlot::FlagInline;
        }
        m_slab.reset();
    }
}

const std::string& ShmRingBuffer::getPath() const noexcept
{
    return m_path;
}

void ShmRingBuffer::logInvalidSlot(std::string_view message, std::size_t length, std::size_t capacity)
{
    const uint64_t count = m_invalidSlotCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (Common::Diagnostics::shouldLogEventCount(count)) {
        PROXY_LOG_WARN("Corrupted or invalid slot in shared memory ring buffer",
            message, length, capacity, count);
    }
}

} // namespace Proxy::Backend::Shm
