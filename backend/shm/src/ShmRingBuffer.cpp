#include "backend/shm/ShmRingBuffer.hpp"
#include "ShmRingState.hpp"
#include "ShmStagedStore.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <limits>
#include <utility>

namespace Proxy::Backend::Shm {

namespace {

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

    std::uint32_t encodeSlotFlags(std::uint32_t storageFlag, ::Backend::PayloadFormat format) noexcept
    {
        return storageFlag | (format == ::Backend::PayloadFormat::Raw ? ShmSlot::FlagFormatRaw : 0U);
    }

    ::Backend::PayloadFormat decodeSlotFormat(std::uint32_t flags) noexcept
    {
        return (flags & ShmSlot::FlagFormatRaw) != 0
            ? ::Backend::PayloadFormat::Raw
            : ::Backend::PayloadFormat::Enveloped;
    }

    void writeStagedSlotDescriptor(
        ShmSlot& slot,
        std::string_view stagedPath,
        std::size_t payloadSize,
        ::Backend::PayloadFormat format) noexcept
    {
        slot.flags = ShmSlot::FlagStagedFile;
        StagedSlotHeader hdr { };
        hdr.fileSize = payloadSize;
        hdr.pathLength = static_cast<std::uint16_t>(stagedPath.size());
        hdr.format = static_cast<std::uint8_t>(format);
        slot.length = static_cast<std::uint32_t>(sizeof(StagedSlotHeader) + stagedPath.size() + 1);
        std::memcpy(slot.payload, &hdr, sizeof(hdr));
        std::memcpy(slot.payload + sizeof(hdr), stagedPath.data(), stagedPath.size());
        slot.payload[sizeof(hdr) + stagedPath.size()] = '\0';
    }

    bool initOrValidateHeader(
        ShmRingState& state,
        const std::string& path,
        std::size_t capacity,
        bool isNewlyCreated)
    {
        const std::size_t slabCapacity = ShmRingBuffer::computeSlabCapacity(capacity);
        if (isNewlyCreated) {
            state.header->version = ShmHeader::Version;
            state.header->capacity = static_cast<std::uint32_t>(capacity);
            state.header->slotPayloadSize = static_cast<std::uint32_t>(ShmRingBuffer::MaxPayloadBytes);
            state.header->slabCapacity = static_cast<std::uint32_t>(slabCapacity);
            state.header->slabBlockSize = static_cast<std::uint32_t>(ShmRingBuffer::DefaultSlabBlockSize);
            state.header->writeIndex.store(0, std::memory_order_release);
            state.header->readIndex.store(0, std::memory_order_release);

            for (std::uint32_t i = 0; i < capacity; ++i) {
                state.slots[i].sequence.store(i, std::memory_order_release);
                state.slots[i].length = 0;
                state.slots[i].flags = ShmSlot::FlagInline;
            }

            state.slab.reset();
            ShmSignaler::init(&state.header->notEmptySync);
            ShmSignaler::init(&state.header->notFullSync);
            std::atomic_thread_fence(std::memory_order_release);
            state.header->magic = ShmHeader::Magic;
            return true;
        }

        if (state.header->magic != ShmHeader::Magic
            || state.header->version != ShmHeader::Version
            || state.header->capacity != capacity
            || state.header->capacity == 0
            || (state.header->capacity & (state.header->capacity - 1)) != 0
            || state.header->slotPayloadSize != ShmRingBuffer::MaxPayloadBytes
            || state.header->slabCapacity != slabCapacity
            || state.header->slabBlockSize != ShmRingBuffer::DefaultSlabBlockSize) {
            PROXY_LOG_ERROR("Shared memory file '{filePath}' has an incompatible header", path);
            return false;
        }
        return true;
    }

} // namespace

ShmRingBuffer::ShmRingBuffer(std::string path, std::size_t capacity, ShmRingRole role)
    : m_path(std::move(path))
{
    if (capacity == 0 || (capacity & (capacity - 1)) != 0
        || capacity > std::numeric_limits<std::uint32_t>::max()) {
        PROXY_LOG_ERROR("Invalid shared memory capacity for '{filePath}'", m_path, capacity);
        return;
    }

    if (capacity > (std::numeric_limits<std::size_t>::max() - sizeof(ShmHeader)) / sizeof(ShmSlot)) {
        PROXY_LOG_ERROR("Shared memory capacity overflows mapping size for '{filePath}'", m_path, capacity);
        return;
    }

    const std::size_t slabCapacity = computeSlabCapacity(capacity);
    const auto layout = ShmRegionLayout::compute(capacity, slabCapacity, DefaultSlabBlockSize);

    auto state = std::make_shared<ShmRingState>();
    state->capacity = capacity;

    const bool mapped = state->mapping.openOrCreate(
        m_path,
        layout.totalBytes,
        [&](std::byte* baseBytes, bool isNewlyCreated) {
            state->header = reinterpret_cast<ShmHeader*>(baseBytes);
            state->slots = reinterpret_cast<ShmSlot*>(baseBytes + layout.slotsOffset);
            state->slab.attach(
                &state->header->slabHead,
                reinterpret_cast<std::atomic<std::uint32_t>*>(baseBytes + layout.slabNextOffset),
                baseBytes + layout.slabStorageOffset,
                slabCapacity,
                DefaultSlabBlockSize);
            return initOrValidateHeader(*state, m_path, capacity, isNewlyCreated);
        });

    if (!mapped) {
        return;
    }

    state->slotLeases.resize(capacity);
    for (std::size_t i = 0; i < capacity; ++i) {
        state->slotLeases[i].slot = &state->slots[i];
        state->slotLeases[i].slabIndex = ShmSlotLease::InvalidSlabIndex;
    }

    state->peerLock.acquire(m_path, role, [&]() {
        const std::uint64_t mask = state->capacity - 1;
        if (role == ShmRingRole::Consumer) {
            // Sole live consumer: any slot before readIndex whose sequence is still `pos + 1`
            // was popped by a crashed consumer and never settled. Queue them in FIFO order so
            // they are replayed intact before advancing from readIndex.
            const std::uint64_t r = state->header->readIndex.load(std::memory_order_acquire);
            const std::uint64_t start = (r > state->capacity) ? (r - state->capacity) : 0;
            for (std::uint64_t pos = start; pos < r; ++pos) {
                const ShmSlot& slot = state->slots[pos & mask];
                if (slot.sequence.load(std::memory_order_acquire) == pos + 1) {
                    state->recoveryPositions.push_back(pos);
                }
            }
            if (!state->recoveryPositions.empty()) {
                state->hasPendingRecovery.store(true, std::memory_order_release);
                PROXY_LOG_INFO("Recovered unsettled in-flight SHM slots for replay on '{filePath}'",
                    m_path, state->recoveryPositions.size());
            }
        } else if (role == ShmRingRole::Producer) {
            // Sole live producer: any slot in [readIndex, writeIndex) whose sequence is still `pos`
            // was claimed by a producer that crashed mid-write. Mark only those slots abandoned so
            // consumers skip them without losing any subsequent committed messages.
            const std::uint64_t r = state->header->readIndex.load(std::memory_order_acquire);
            const std::uint64_t w = state->header->writeIndex.load(std::memory_order_acquire);
            if (w > r && (w - r) <= state->capacity) {
                std::size_t abandoned = 0;
                for (std::uint64_t pos = r; pos < w; ++pos) {
                    ShmSlot& slot = state->slots[pos & mask];
                    if (slot.sequence.load(std::memory_order_acquire) == pos) {
                        if ((slot.flags & ShmSlot::FlagStorageMask) == ShmSlot::FlagIndirect) {
                            std::uint32_t leakedSlabIdx = ShmSlabAllocator::InvalidIndex;
                            std::memcpy(&leakedSlabIdx, slot.payload, sizeof(leakedSlabIdx));
                            if (leakedSlabIdx < state->slab.capacity()) {
                                state->slab.release(leakedSlabIdx);
                            }
                        }
                        slot.length = 0;
                        slot.flags = ShmSlot::FlagAbandoned;
                        slot.sequence.store(pos + 1, std::memory_order_release);
                        ++abandoned;
                    }
                }
                if (abandoned > 0) {
                    ShmSignaler::notifyAll(&state->header->notEmptySync);
                    PROXY_LOG_WARN("Marked abandoned uncommitted SHM write slots on '{filePath}'",
                        m_path, abandoned);
                }
            }
        }
    });

    m_state = std::move(state);
}

ShmRingBuffer::~ShmRingBuffer() = default;
ShmRingBuffer::ShmRingBuffer(ShmRingBuffer&& other) noexcept = default;
ShmRingBuffer& ShmRingBuffer::operator=(ShmRingBuffer&& other) noexcept = default;

bool ShmRingBuffer::isValid() const noexcept
{
    return m_state && m_state->isValid();
}

ShmSyncBlock* ShmRingBuffer::notEmptySync() noexcept
{
    return (m_state && m_state->header) ? &m_state->header->notEmptySync : nullptr;
}

ShmSyncBlock* ShmRingBuffer::notFullSync() noexcept
{
    return (m_state && m_state->header) ? &m_state->header->notFullSync : nullptr;
}

std::size_t ShmRingBuffer::maxMessageBytes() const noexcept
{
    return m_state ? m_state->slab.blockSize() : 0;
}

bool ShmRingBuffer::push(
    Common::Compat::span<const std::byte> message,
    ::Backend::PayloadFormat format,
    std::uint64_t timestampNs)
{
    const std::array<Common::Compat::span<const std::byte>, 1> segments { message };
    return pushSegments(segments, format, timestampNs);
}

bool ShmRingBuffer::pushSegments(
    Common::Compat::span<const Common::Compat::span<const std::byte>> segments,
    ::Backend::PayloadFormat format,
    std::uint64_t timestampNs)
{
    if (!isValid()) {
        return false;
    }

    std::size_t totalBytes = 0;
    for (const auto& seg : segments) {
        totalBytes += seg.size();
    }

    auto& state = *m_state;
    const std::uint64_t mask = state.capacity - 1;
    const bool isStaged = (totalBytes > state.slab.blockSize());
    const bool isIndirect = (!isStaged && totalBytes > MaxPayloadBytes);

    // Pre-check ring availability before allocating a slab block or staging a Tier-3 file,
    // avoiding file create/unlink churn under backpressure retry loops.
    if (isIndirect || isStaged) {
        const std::uint64_t probePos = state.header->writeIndex.load(std::memory_order_relaxed);
        const std::uint64_t probeSeq = state.slots[probePos & mask].sequence.load(std::memory_order_acquire);
        if (static_cast<std::int64_t>(probeSeq) - static_cast<std::int64_t>(probePos) < 0) {
            return false;
        }
    }

    std::uint32_t slabIdx = ShmSlabAllocator::InvalidIndex;
    StagedWriteResult staged;

    if (isIndirect) {
        slabIdx = state.slab.acquire();
        if (slabIdx == ShmSlabAllocator::InvalidIndex) {
            return false;
        }
        std::size_t offset = 0;
        std::byte* dst = state.slab.blockData(slabIdx);
        for (const auto& seg : segments) {
            if (!seg.empty()) {
                std::memcpy(dst + offset, seg.data(), seg.size());
                offset += seg.size();
            }
        }
    } else if (isStaged) {
        staged = ShmStagedStore::stage(totalBytes, segments, timestampNs, MaxPayloadBytes);
        if (!staged.isValid()) {
            return false;
        }
    }

    std::uint64_t pos = state.header->writeIndex.load(std::memory_order_relaxed);

    while (true) {
        ShmSlot& slot = state.slots[pos & mask];
        const std::uint64_t seq = slot.sequence.load(std::memory_order_acquire);
        const std::int64_t diff = static_cast<std::int64_t>(seq) - static_cast<std::int64_t>(pos);

        if (diff == 0) {
            if (state.header->writeIndex.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
                if (isStaged) {
                    writeStagedSlotDescriptor(slot, staged.path, totalBytes, format);
                } else if (isIndirect) {
                    slot.length = static_cast<std::uint32_t>(totalBytes);
                    slot.flags = encodeSlotFlags(ShmSlot::FlagIndirect, format);
                    std::memcpy(slot.payload, &slabIdx, sizeof(slabIdx));
                } else {
                    slot.length = static_cast<std::uint32_t>(totalBytes);
                    slot.flags = encodeSlotFlags(ShmSlot::FlagInline, format);
                    std::size_t offset = 0;
                    for (const auto& seg : segments) {
                        if (!seg.empty()) {
                            std::memcpy(slot.payload + offset, seg.data(), seg.size());
                            offset += seg.size();
                        }
                    }
                }
                slot.sequence.store(pos + 1, std::memory_order_release);
                ShmSignaler::notifyOneIfWaiting(&state.header->notEmptySync);
                return true;
            }
        } else if (diff < 0) {
            if (isIndirect) {
                state.slab.release(slabIdx);
            } else if (isStaged) {
                ShmStagedStore::abortStage(staged);
            }
            return false;
        } else {
            pos = state.header->writeIndex.load(std::memory_order_relaxed);
        }
    }
}

bool ShmRingBuffer::pushStagedRef(
    std::string_view stagedPath,
    std::size_t payloadSize,
    ::Backend::PayloadFormat format)
{
    if (!isValid() || stagedPath.empty()
        || sizeof(StagedSlotHeader) + stagedPath.size() + 1 > MaxPayloadBytes) {
        return false;
    }

    auto& state = *m_state;
    const std::uint64_t mask = state.capacity - 1;
    std::uint64_t pos = state.header->writeIndex.load(std::memory_order_relaxed);

    while (true) {
        ShmSlot& slot = state.slots[pos & mask];
        const std::uint64_t seq = slot.sequence.load(std::memory_order_acquire);
        const std::int64_t diff = static_cast<std::int64_t>(seq) - static_cast<std::int64_t>(pos);

        if (diff == 0) {
            if (state.header->writeIndex.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
                writeStagedSlotDescriptor(slot, stagedPath, payloadSize, format);
                slot.sequence.store(pos + 1, std::memory_order_release);
                ShmSignaler::notifyOneIfWaiting(&state.header->notEmptySync);
                return true;
            }
        } else if (diff < 0) {
            return false;
        } else {
            pos = state.header->writeIndex.load(std::memory_order_relaxed);
        }
    }
}

std::size_t ShmRingBuffer::pushBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages)
{
    if (!isValid() || messages.empty()) {
        return 0;
    }

    auto& state = *m_state;
    const std::uint64_t mask = state.capacity - 1;
    std::size_t total = 0;

    while (total < messages.size()) {
        if (messages[total].size() > MaxPayloadBytes) {
            if (!push(messages[total])) {
                break;
            }
            ++total;
            continue;
        }

        std::size_t inlineRun = 0;
        const std::size_t maxRun = std::min(messages.size() - total, state.capacity);
        while (inlineRun < maxRun && messages[total + inlineRun].size() <= MaxPayloadBytes) {
            ++inlineRun;
        }

        std::uint64_t pos = state.header->writeIndex.load(std::memory_order_relaxed);
        std::size_t claimed = 0;
        while (true) {
            std::size_t avail = 0;
            bool raced = false;
            while (avail < inlineRun) {
                const std::uint64_t seq = state.slots[(pos + avail) & mask].sequence.load(std::memory_order_acquire);
                const std::int64_t diff = static_cast<std::int64_t>(seq) - static_cast<std::int64_t>(pos + avail);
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
                pos = state.header->writeIndex.load(std::memory_order_relaxed);
                continue;
            }
            if (avail == 0) {
                break;
            }
            if (state.header->writeIndex.compare_exchange_weak(pos, pos + avail, std::memory_order_relaxed)) {
                claimed = avail;
                break;
            }
        }

        if (claimed == 0) {
            break;
        }

        for (std::size_t k = 0; k < claimed; ++k) {
            ShmSlot& slot = state.slots[(pos + k) & mask];
            const auto& msg = messages[total + k];
            slot.length = static_cast<std::uint32_t>(msg.size());
            slot.flags = ShmSlot::FlagInline;
            if (!msg.empty()) {
                std::memcpy(slot.payload, msg.data(), msg.size());
            }
            slot.sequence.store(pos + k + 1, std::memory_order_release);
        }
        ShmSignaler::notifyOneIfWaiting(&state.header->notEmptySync);
        total += claimed;
    }
    return total;
}

bool ShmRingBuffer::validateClaimedSlot(ShmSlot& slot, std::uint64_t pos)
{
    auto& state = *m_state;
    const std::size_t length = slot.length;
    const char* errorMsg = nullptr;
    std::size_t errorValue = length;
    std::size_t errorLimit = 0;

    if ((slot.flags & ~(ShmSlot::FlagStorageMask | ShmSlot::FlagFormatRaw)) == 0) {
        switch (slot.flags & ShmSlot::FlagStorageMask) {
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
            if (length <= state.slab.blockSize() && slabIdx < state.slab.capacity()) {
                return true;
            }
            errorMsg = "shared-memory indirect slab descriptor is invalid";
            errorLimit = state.slab.blockSize();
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
        case ShmSlot::FlagAbandoned: {
            state.releaseSlot(slot, pos + state.capacity);
            PROXY_LOG_WARN_EVERY(std::chrono::seconds(5), "Skipped abandoned SHM slot from crashed producer on '{filePath}'",
                m_path, pos);
            return false;
        }
        default:
            errorMsg = "shared-memory slot has unknown flags";
            errorValue = slot.flags;
            errorLimit = ShmSlot::FlagStagedFile;
            break;
        }
    } else {
        errorMsg = "shared-memory slot has unknown flags";
        errorValue = slot.flags;
        errorLimit = ShmSlot::FlagStagedFile;
    }

    state.releaseSlot(slot, pos + state.capacity);
    state.corrupted.store(true, std::memory_order_relaxed);
    logInvalidSlot(errorMsg, errorValue, errorLimit);
    return false;
}

const std::byte* ShmRingBuffer::resolveSlotPayload(const ShmSlot& slot, std::uint32_t& outSlabIdx) const noexcept
{
    if ((slot.flags & ShmSlot::FlagStorageMask) == ShmSlot::FlagIndirect) {
        std::memcpy(&outSlabIdx, slot.payload, sizeof(outSlabIdx));
        return m_state->slab.blockData(outSlabIdx);
    }
    outSlabIdx = ShmSlabAllocator::InvalidIndex;
    return reinterpret_cast<const std::byte*>(slot.payload);
}

ShmSlot* ShmRingBuffer::claimNextReadSlot(std::uint64_t& outPos, std::size_t& outSlotIdx) noexcept
{
    if (!isValid()) {
        return nullptr;
    }

    auto& state = *m_state;
    const std::uint64_t mask = state.capacity - 1;
    std::uint64_t pos = state.header->readIndex.load(std::memory_order_relaxed);

    while (true) {
        const std::size_t slotIdx = static_cast<std::size_t>(pos & mask);
        ShmSlot& slot = state.slots[slotIdx];
        const std::uint64_t seq = slot.sequence.load(std::memory_order_acquire);
        const std::int64_t diff = static_cast<std::int64_t>(seq) - static_cast<std::int64_t>(pos + 1);

        if (diff == 0) {
            if (state.header->readIndex.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
                if ((slot.flags & ShmSlot::FlagStorageMask) == ShmSlot::FlagAbandoned) {
                    static_cast<void>(validateClaimedSlot(slot, pos));
                    pos = state.header->readIndex.load(std::memory_order_relaxed);
                    continue;
                }
                outPos = pos;
                outSlotIdx = slotIdx;
                return validateClaimedSlot(slot, pos) ? &slot : nullptr;
            }
        } else if (diff < 0) {
            return nullptr;
        } else {
            pos = state.header->readIndex.load(std::memory_order_relaxed);
        }
    }
}

std::size_t ShmRingBuffer::populateFrameFromClaimedSlot(
    ShmSlot& shmSlot,
    std::uint64_t pos,
    std::size_t slotIdx,
    ::Backend::IngressFrame& frame)
{
    auto& state = *m_state;
    switch (shmSlot.flags & ShmSlot::FlagStorageMask) {
    case ShmSlot::FlagInline:
    case ShmSlot::FlagIndirect: {
        const std::size_t length = shmSlot.length;
        auto& slotLease = state.slotLeases[slotIdx];
        slotLease.owner = m_state;
        slotLease.releaseSequence = pos + state.capacity;

        const std::byte* payloadPtr = resolveSlotPayload(shmSlot, slotLease.slabIndex);
        const auto format = decodeSlotFormat(shmSlot.flags);
        Common::Compat::span<const std::byte> payloadView(payloadPtr, length);
        frame.assign(
            payloadView,
            ::Backend::Lease::make<ShmSlotLease, &ShmSlotLease::settle, nullptr, &ShmSlotLease::describe, &ShmSlotLease::settleBatch>(&slotLease),
            format);
        return length;
    }
    case ShmSlot::FlagStagedFile: {
        StagedSlotHeader hdr { };
        std::memcpy(&hdr, shmSlot.payload, sizeof(hdr));
        std::string stagedPath(
            reinterpret_cast<const char*>(shmSlot.payload + sizeof(StagedSlotHeader)),
            hdr.pathLength);

        auto& slotLease = state.slotLeases[slotIdx];
        slotLease.owner = m_state;
        slotLease.releaseSequence = pos + state.capacity;
        slotLease.slabIndex = ShmSlotLease::InvalidSlabIndex;

        return ShmStagedStore::openFrame(
            std::move(stagedPath),
            static_cast<std::size_t>(hdr.fileSize),
            static_cast<::Backend::PayloadFormat>(hdr.format),
            frame,
            ::Backend::Lease::make<ShmSlotLease, &ShmSlotLease::settle, nullptr, &ShmSlotLease::describe, &ShmSlotLease::settleBatch>(&slotLease));
    }
    default:
        state.releaseSlot(shmSlot, pos + state.capacity);
        return 0;
    }
}

std::size_t ShmRingBuffer::popRecoveredFrames(Common::Compat::span<::Backend::IngressFrame> frames)
{
    auto& state = *m_state;
    const std::uint64_t mask = state.capacity - 1;
    std::size_t outCount = 0;

    while (outCount < frames.size()) {
        std::uint64_t pos = 0;
        {
            std::lock_guard lock(state.recoveryMutex);
            if (state.recoveryPositions.empty()) {
                state.hasPendingRecovery.store(false, std::memory_order_release);
                break;
            }
            pos = state.recoveryPositions.front();
            state.recoveryPositions.pop_front();
            if (state.recoveryPositions.empty()) {
                state.hasPendingRecovery.store(false, std::memory_order_release);
            }
        }

        const std::size_t slotIdx = static_cast<std::size_t>(pos & mask);
        ShmSlot& shmSlot = state.slots[slotIdx];
        if (shmSlot.sequence.load(std::memory_order_acquire) != pos + 1) {
            continue;
        }
        if (!validateClaimedSlot(shmSlot, pos)) {
            continue;
        }
        frames[outCount].reset();
        if (populateFrameFromClaimedSlot(shmSlot, pos, slotIdx, frames[outCount]) > 0) {
            ++outCount;
        }
    }

    return outCount;
}

std::size_t ShmRingBuffer::popFrame(::Backend::IngressFrame& frame)
{
    frame.reset();
    if (!isValid()) {
        return 0;
    }

    if (m_state->hasPendingRecovery.load(std::memory_order_relaxed)) [[unlikely]] {
        Common::Compat::span<::Backend::IngressFrame> single(&frame, 1);
        if (popRecoveredFrames(single) > 0) {
            return frame.size();
        }
    }

    std::uint64_t pos = 0;
    std::size_t slotIdx = 0;

    ShmSlot* shmSlot = claimNextReadSlot(pos, slotIdx);
    if (!shmSlot) {
        return 0;
    }
    return populateFrameFromClaimedSlot(*shmSlot, pos, slotIdx, frame);
}

std::size_t ShmRingBuffer::popBatch(Common::Compat::span<::Backend::IngressFrame> frames)
{
    if (!isValid() || frames.empty()) {
        return 0;
    }

    auto& state = *m_state;
    if (state.hasPendingRecovery.load(std::memory_order_relaxed)) [[unlikely]] {
        const std::size_t recovered = popRecoveredFrames(frames);
        if (recovered > 0) {
            return recovered;
        }
    }
    const std::uint64_t mask = state.capacity - 1;
    const std::size_t maxCount = std::min(frames.size(), state.capacity);

    std::uint64_t pos = state.header->readIndex.load(std::memory_order_relaxed);
    std::size_t claimed = 0;
    while (true) {
        std::size_t avail = 0;
        bool raced = false;
        while (avail < maxCount) {
            const std::uint64_t seq = state.slots[(pos + avail) & mask].sequence.load(std::memory_order_acquire);
            const std::int64_t diff = static_cast<std::int64_t>(seq) - static_cast<std::int64_t>(pos + avail + 1);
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
            pos = state.header->readIndex.load(std::memory_order_relaxed);
            continue;
        }
        if (avail == 0) {
            return 0;
        }
        if (state.header->readIndex.compare_exchange_weak(pos, pos + avail, std::memory_order_relaxed)) {
            claimed = avail;
            break;
        }
    }

    std::size_t outCount = 0;
    for (std::size_t k = 0; k < claimed; ++k) {
        const std::uint64_t slotPos = pos + k;
        const std::size_t slotIdx = static_cast<std::size_t>(slotPos & mask);
        ShmSlot& shmSlot = state.slots[slotIdx];
        if (!validateClaimedSlot(shmSlot, slotPos)) {
            continue;
        }
        frames[outCount].reset();
        if (populateFrameFromClaimedSlot(shmSlot, slotPos, slotIdx, frames[outCount]) > 0) {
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
    const std::uint64_t w = m_state->header->writeIndex.load(std::memory_order_relaxed);
    const std::uint64_t r = m_state->header->readIndex.load(std::memory_order_relaxed);
    return (w >= r && w - r <= m_state->capacity) ? static_cast<std::size_t>(w - r) : 0;
}

bool ShmRingBuffer::empty() const noexcept
{
    return size() == 0
        && (!m_state || !m_state->hasPendingRecovery.load(std::memory_order_relaxed));
}

bool ShmRingBuffer::full() const noexcept
{
    if (!isValid()) {
        return true;
    }
    return size() >= m_state->capacity;
}

void ShmRingBuffer::reset()
{
    if (!isValid()) {
        return;
    }
    auto& state = *m_state;
    {
        std::lock_guard lock(state.recoveryMutex);
        state.recoveryPositions.clear();
        state.hasPendingRecovery.store(false, std::memory_order_release);
    }
    state.header->writeIndex.store(0, std::memory_order_release);
    state.header->readIndex.store(0, std::memory_order_release);
    for (std::uint32_t i = 0; i < state.capacity; ++i) {
        state.slots[i].sequence.store(i, std::memory_order_release);
        state.slots[i].length = 0;
        state.slots[i].flags = ShmSlot::FlagInline;
    }
    state.slab.reset();
}

const std::string& ShmRingBuffer::getPath() const noexcept
{
    return m_path;
}

bool ShmRingBuffer::recoverAbandonedWriteSlot()
{
    if (!isValid()) {
        return false;
    }

    auto& state = *m_state;
    const std::uint64_t r = state.header->readIndex.load(std::memory_order_acquire);
    const std::uint64_t w = state.header->writeIndex.load(std::memory_order_acquire);
    if (w <= r || (w - r) > state.capacity) {
        return false;
    }

    const std::uint64_t mask = state.capacity - 1;
    ShmSlot& slot = state.slots[r & mask];
    const std::uint64_t seq = slot.sequence.load(std::memory_order_acquire);
    if (seq == r + 1) {
        return true;
    }
    if (seq != r) {
        return false;
    }

    // Cold path: a slot is claimed (writeIndex > readIndex) but uncommitted.
    // If no live producer process holds the producer lock, skip it immediately.
    // In MPMC mode (other producers still alive), skip the slot if the exact same
    // readIndex has remained uncommitted for > 5 seconds (indicating a crashed peer).
    if (state.peerLock.hasLiveProducers()) {
        constexpr auto kMpmcAbandonTimeout = std::chrono::seconds(5);
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard lock(state.stuckWriteMutex);
        if (!state.hasStuckWritePos || state.stuckWritePos != r) {
            state.stuckWritePos = r;
            state.stuckWriteSince = now;
            state.hasStuckWritePos = true;
            return false;
        }
        if ((now - state.stuckWriteSince) < kMpmcAbandonTimeout) {
            return false;
        }
    }

    // Re-check sequence after probing the lock/timeout in case the producer committed cleanly.
    const std::uint64_t recheckSeq = slot.sequence.load(std::memory_order_acquire);
    if (recheckSeq == r + 1) {
        std::lock_guard lock(state.stuckWriteMutex);
        state.hasStuckWritePos = false;
        return true;
    }
    if (recheckSeq != r) {
        return false;
    }

    std::uint64_t expected = r;
    if (state.header->readIndex.compare_exchange_strong(expected, r + 1, std::memory_order_acq_rel)) {
        {
            std::lock_guard lock(state.stuckWriteMutex);
            state.hasStuckWritePos = false;
        }
        if ((slot.flags & ShmSlot::FlagStorageMask) == ShmSlot::FlagIndirect) {
            std::uint32_t leakedSlabIdx = ShmSlabAllocator::InvalidIndex;
            std::memcpy(&leakedSlabIdx, slot.payload, sizeof(leakedSlabIdx));
            if (leakedSlabIdx < state.slab.capacity()) {
                state.slab.release(leakedSlabIdx);
            }
        }
        state.releaseSlot(slot, r + state.capacity);
        PROXY_LOG_WARN_EVERY(std::chrono::seconds(5), "Skipped stuck uncommitted SHM write slot from dead producer on '{filePath}'",
            m_path, r);
        return true;
    }

    return false;
}

std::size_t ShmRingBuffer::pendingRecoveryCount() const noexcept
{
    if (!m_state || !m_state->hasPendingRecovery.load(std::memory_order_relaxed)) {
        return 0;
    }
    std::lock_guard lock(m_state->recoveryMutex);
    return m_state->recoveryPositions.size();
}

void ShmRingBuffer::logInvalidSlot(std::string_view message, std::size_t length, std::size_t capacity)
{
    PROXY_LOG_WARN_EVERY(std::chrono::seconds(5), "Corrupted or invalid slot in shared memory ring buffer",
        message, length, capacity);
}

} // namespace Proxy::Backend::Shm
