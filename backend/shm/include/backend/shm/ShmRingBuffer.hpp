#pragma once

#include "backend/message/IngressFrame.hpp"
#include "backend/message/PayloadFormat.hpp"
#include "backend/shm/sync/ShmSignaler.hpp"
#include "common/compat/Span.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace Proxy::Backend::Shm {

struct ShmRingState;

/**
 * @brief Role of a `ShmRingBuffer` attachment for cold-path crash recovery.
 *
 * - `Consumer`: Acquires a shared lock on `<path>.cons.lock` (probing exclusive first to replay
 *   any unsettled in-flight slots left behind by a crashed consumer).
 * - `Producer`: Acquires a shared lock on `<path>.prod.lock` (probing exclusive first to mark
 *   any uncommitted write slots left behind by a crashed producer as `FlagAbandoned`).
 * - `Unspecified`: No role lock acquired; behaves as a raw ring attachment.
 */
enum class ShmRingRole {
    Unspecified,
    Producer,
    Consumer
};

/**
 * @brief Fixed-size 2048-byte slot in the shared-memory ring buffer.
 *
 * Three-tier storage model so small packets stay cache-local without capping payload size:
 * - Tier 1 (`FlagInline`): Payloads up to `MaxPayloadBytes` (1976 B) are copied inline in `payload`.
 * - Tier 2 (`FlagIndirect`): Payloads up to `DefaultSlabBlockSize` (~64 KB) live in `ShmSlabAllocator`;
 *   `payload[0..4)` stores the `uint32_t` slab block index.
 * - Tier 3 (`FlagStagedFile`): Larger payloads are staged to a refcounted shared file referenced from `payload`.
 *
 * `FlagAbandoned` marks a slot whose producer crashed mid-write so consumers skip only that slot
 * without dropping subsequent committed messages.
 *
 * `FlagFormatRaw` (bit 8) records `PayloadFormat::Raw` vs `PayloadFormat::Enveloped` for inline/indirect slots.
 */
struct alignas(64) ShmSlot {
    static constexpr std::uint32_t FlagInline = 0;
    static constexpr std::uint32_t FlagIndirect = 1;
    static constexpr std::uint32_t FlagStagedFile = 2;
    static constexpr std::uint32_t FlagAbandoned = 3;
    static constexpr std::uint32_t FlagStorageMask = 0xFFU;
    static constexpr std::uint32_t FlagFormatRaw = 1U << 8;

    alignas(64) std::atomic<std::uint64_t> sequence { 0 };
    std::uint32_t length { 0 };
    std::uint32_t flags { FlagInline };
    std::uint8_t payload[1976];
};

static_assert(sizeof(ShmSlot) == 2048, "ShmSlot must be exactly 2048 bytes");

/**
 * @brief Shared control block at offset 0 of the memory-mapped region.
 *
 * Hot atomics (`writeIndex`, `readIndex`, `slabHead`) and sync blocks sit on separate
 * 64-byte cache lines to eliminate false sharing across producer and consumer cores.
 */
struct alignas(64) ShmHeader {
    static constexpr std::uint32_t Magic = 0x50525859; // 'PRXY'
    static constexpr std::uint32_t Version = 6; // Version 6: lock-free ShmSyncBlock + inline PayloadFormat flag

    std::uint32_t magic { Magic };
    std::uint32_t version { Version };
    std::uint32_t capacity { 1024 };
    std::uint32_t slotPayloadSize { 1976 };
    std::uint32_t slabCapacity { 64 };
    std::uint32_t slabBlockSize { 65664 };

    std::uint8_t reserved1[40] { 0 };

    alignas(64) std::atomic<std::uint64_t> writeIndex { 0 };
    std::uint8_t reserved2[56] { 0 };

    alignas(64) std::atomic<std::uint64_t> readIndex { 0 };
    std::uint8_t reserved3[56] { 0 };

    alignas(64) std::atomic<std::uint64_t> slabHead { 0 };
    std::uint8_t reserved4[56] { 0 };

    alignas(64) ShmSyncBlock notEmptySync;
    alignas(64) ShmSyncBlock notFullSync;
};

/**
 * @brief Lock-free multi-producer multi-consumer (MPMC) shared-memory ring buffer.
 *
 * Backing file layout:
 * `[ ShmHeader ] -> [ ShmSlot x capacity ] -> [ slab next-free links ] -> [ slab blocks ]`
 *
 * Transport-pure: operates on opaque byte spans (or scatter-gather segments) without
 * knowing about higher-level message envelope encoding.
 */
class ShmRingBuffer {
public:
    static constexpr std::size_t DefaultCapacity = 1024;
    static constexpr std::size_t MaxPayloadBytes = 1976;
    static constexpr std::size_t DefaultSlabCapacity = 64;
    static constexpr std::size_t MaxAutoSlabCapacity = 1024;
    static constexpr std::size_t DefaultSlabBlockSize = 65664;

    static constexpr std::size_t computeSlabCapacity(std::size_t ringCapacity) noexcept
    {
        const std::size_t scaled = ringCapacity / 16;
        if (scaled < DefaultSlabCapacity) {
            return DefaultSlabCapacity;
        }
        return scaled > MaxAutoSlabCapacity ? MaxAutoSlabCapacity : scaled;
    }

    explicit ShmRingBuffer(
        std::string path,
        std::size_t capacity = DefaultCapacity,
        ShmRingRole role = ShmRingRole::Unspecified);
    ~ShmRingBuffer();

    ShmRingBuffer(const ShmRingBuffer&) = delete;
    ShmRingBuffer& operator=(const ShmRingBuffer&) = delete;
    ShmRingBuffer(ShmRingBuffer&& other) noexcept;
    ShmRingBuffer& operator=(ShmRingBuffer&& other) noexcept;

    [[nodiscard]] bool isValid() const noexcept;

    /**
     * @brief Writes a single byte span into the ring buffer (or Tier-2 slab / Tier-3 staged file).
     */
    bool push(
        Common::Compat::span<const std::byte> message,
        ::Backend::PayloadFormat format = ::Backend::PayloadFormat::Enveloped,
        std::uint64_t timestampNs = 0);

    /**
     * @brief Writes scatter-gather @p segments contiguously into the ring buffer without intermediate heap allocation.
     */
    bool pushSegments(
        Common::Compat::span<const Common::Compat::span<const std::byte>> segments,
        ::Backend::PayloadFormat format = ::Backend::PayloadFormat::Enveloped,
        std::uint64_t timestampNs = 0);

    /**
     * @brief Pushes a `FlagStagedFile` slot referencing an existing staged file (zero copy / zero file write).
     */
    bool pushStagedRef(
        std::string_view stagedPath,
        std::size_t payloadSize,
        ::Backend::PayloadFormat format = ::Backend::PayloadFormat::Raw);

    /**
     * @brief Lock-free vectorized push writing a batch of messages into reserved ring slots.
     */
    std::size_t pushBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages);

    /**
     * @brief Vectorized zero-copy reception draining up to `frames.size()` messages from the ring buffer.
     */
    std::size_t popBatch(Common::Compat::span<::Backend::IngressFrame> frames);

    /**
     * @brief Populates @p frame with a zero-copy view and settlement lease for the next available ring slot.
     */
    std::size_t popFrame(::Backend::IngressFrame& frame);

    [[nodiscard]] std::size_t maxMessageBytes() const noexcept;
    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] bool empty() const noexcept;
    [[nodiscard]] bool full() const noexcept;
    void reset();
    [[nodiscard]] const std::string& getPath() const noexcept;

    /**
     * @brief Cold-path recovery for a ring stalled by a producer that crashed mid-write.
     *
     * Checks whether `readIndex < writeIndex` with an uncommitted slot (`sequence == readIndex`)
     * while no live producer holds `<path>.prod.lock`. If so, skips only that single stuck slot
     * so consumption resumes on all subsequent committed messages.
     *
     * @return `true` if a stuck slot was skipped or the head slot became readable, `false` otherwise.
     */
    bool recoverAbandonedWriteSlot();

    /**
     * @brief Returns the number of unsettled in-flight slots queued for replay on this consumer.
     */
    [[nodiscard]] std::size_t pendingRecoveryCount() const noexcept;

    template <typename Pred>
    bool waitForReadable(Pred&& ready, ShmSignaler::Timeout timeout) noexcept
    {
        auto* sync = notEmptySync();
        return sync
            ? ShmSignaler::waitUntil(sync, std::forward<Pred>(ready), timeout)
            : ready();
    }

    template <typename Pred>
    bool waitForWritable(Pred&& ready, ShmSignaler::Timeout timeout) noexcept
    {
        auto* sync = notFullSync();
        return sync
            ? ShmSignaler::waitUntil(sync, std::forward<Pred>(ready), timeout)
            : ready();
    }

private:
    [[nodiscard]] ShmSyncBlock* notEmptySync() noexcept;
    [[nodiscard]] ShmSyncBlock* notFullSync() noexcept;
    [[nodiscard]] bool validateClaimedSlot(ShmSlot& slot, std::uint64_t pos);
    [[nodiscard]] const std::byte* resolveSlotPayload(const ShmSlot& slot, std::uint32_t& outSlabIdx) const noexcept;
    [[nodiscard]] ShmSlot* claimNextReadSlot(std::uint64_t& outPos, std::size_t& outSlotIdx) noexcept;
    std::size_t popRecoveredFrames(Common::Compat::span<::Backend::IngressFrame> frames);
    std::size_t populateFrameFromClaimedSlot(
        ShmSlot& shmSlot,
        std::uint64_t pos,
        std::size_t slotIdx,
        ::Backend::IngressFrame& frame);
    void logInvalidSlot(std::string_view message, std::size_t length, std::size_t capacity);

    std::string m_path;
    std::shared_ptr<ShmRingState> m_state;
};

} // namespace Proxy::Backend::Shm
