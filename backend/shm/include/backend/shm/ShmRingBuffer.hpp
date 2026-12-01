#pragma once

#include "backend/message/EnvelopeHeader.hpp"
#include "backend/message/IngressFrame.hpp"
#include "backend/shm/ShmSlabAllocator.hpp"
#include "backend/shm/ShmSlotLease.hpp"
#include "backend/shm/sync/ShmSignaler.hpp"
#include "common/compat/Span.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Proxy::Backend::Shm {

/**
 * @brief Fixed-size 2048-byte slot in the shared-memory ring buffer.
 *
 * Designed as a two-tier storage slot so small packets stay fast without limiting
 * message size:
 * - Inline (`flags == FlagInline`): Payloads up to `MaxPayloadBytes` (1976 B) are
 *   copied straight into `payload`, keeping common network packets compact and cache-local.
 * - Indirect (`flags == FlagIndirect`): Larger payloads (up to `DefaultSlabBlockSize`)
 *   are stored in an out-of-band `ShmSlabAllocator` block instead of inflating every ring
 *   slot. The first 4 bytes of `payload` hold the `uint32_t` slab block index.
 *
 * The atomic `sequence` counter acts as a per-slot ticket for lock-free coordination
 * across processes: a producer claims a slot when `sequence == writePos`, and a consumer
 * reads it when `sequence == readPos + 1`.
 */
struct alignas(64) ShmSlot {
    static constexpr uint32_t FlagInline = 0; ///< Payload bytes are stored inline in `payload[0..length)`.
    static constexpr uint32_t FlagIndirect = 1; ///< Payload resides in `ShmSlabAllocator`; `payload[0..4)` holds `uint32_t slabIndex`.
    static constexpr uint32_t FlagStagedFile = 2; ///< Oversized payload resides in a staged file; `payload` holds `StagedSlotHeader` + path.

    alignas(64) std::atomic<uint64_t> sequence { 0 };
    uint32_t length { 0 };
    uint8_t payload[1976];
    uint32_t flags { FlagInline };
};

static_assert(sizeof(ShmSlot) == 2048, "ShmSlot must be exactly 2048 bytes");

/**
 * @brief Shared control block at offset 0 of the memory-mapped region.
 *
 * Producer and consumer processes map the same backing file into their address spaces,
 * allowing them to coordinate via atomic indices in shared RAM without kernel syscalls.
 * Hot atomics (`writeIndex`, `readIndex`, `slabHead`) are padded onto separate 64-byte
 * cache lines so concurrent CPU cores do not invalidate each other's caches (false sharing).
 */
struct alignas(64) ShmHeader {
    static constexpr uint32_t Magic = 0x50525859; // 'PRXY'
    static constexpr uint32_t Version = 5; // Version 5: scaled slab capacity + notFullWaiters

    uint32_t magic { Magic };
    uint32_t version { Version };
    uint32_t capacity { 1024 };
    uint32_t slotPayloadSize { 1976 };
    uint32_t slabCapacity { 64 };
    uint32_t slabBlockSize { 65664 };

    uint8_t reserved1[40] { 0 };

    alignas(64) std::atomic<uint64_t> writeIndex { 0 };
    uint8_t reserved2[56] { 0 };

    alignas(64) std::atomic<uint64_t> readIndex { 0 };
    uint8_t reserved3[56] { 0 };

    alignas(64) std::atomic<uint64_t> slabHead { 0 }; ///< Shared free-list head for the embedded `ShmSlabAllocator`.
    uint8_t reserved4[56] { 0 };

    alignas(64) std::atomic<uint32_t> notFullWaiters { 0 }; ///< Active producers waiting on `notFullSync` (for slot or slab).
    std::atomic<uint32_t> notEmptyWaiters { 0 }; ///< Active consumers waiting on `notEmptySync`.
    uint8_t reserved5[56] { 0 };

    alignas(64) ShmSyncBlock notEmptySync;
    alignas(64) ShmSyncBlock notFullSync;
};

/**
 * @brief Lock-free multi-producer multi-consumer (MPMC) shared-memory ring buffer.
 *
 * Because `mmap` shares the same physical RAM pages across processes, steady-state sends
 * and receives are just `memcpy` + atomic operations—zero mutexes and zero syscalls.
 *
 * Backing file layout:
 * `[ ShmHeader ] -> [ ShmSlot x capacity ] -> [ slab next-free links ] -> [ slab blocks ]`
 *
 * Small messages (<= 1976 B) travel inline in `ShmSlot`; larger messages (up to ~64 KB)
 * are placed in `ShmSlabAllocator` and referenced by index from `ShmSlot`.
 */
class ShmRingBuffer {
public:
    static constexpr std::size_t DefaultCapacity = 1024;
    static constexpr std::size_t MaxPayloadBytes = 1976;
    static constexpr std::size_t DefaultSlabCapacity = 64;
    static constexpr std::size_t MaxAutoSlabCapacity = 1024;
    static constexpr std::size_t DefaultSlabBlockSize = 65664;

    /**
     * @brief Computes the slab block count scaled to the ring buffer capacity.
     */
    static constexpr std::size_t computeSlabCapacity(std::size_t ringCapacity) noexcept
    {
        const std::size_t scaled = ringCapacity / 16;
        if (scaled < DefaultSlabCapacity) {
            return DefaultSlabCapacity;
        }
        return scaled > MaxAutoSlabCapacity ? MaxAutoSlabCapacity : scaled;
    }

    /**
     * @brief Constructs and maps the shared memory ring buffer.
     *
     * @param path File system or shared memory path.
     * @param capacity Number of ring buffer slots (must be a power of two).
     */
    explicit ShmRingBuffer(std::string path, std::size_t capacity = DefaultCapacity);
    ~ShmRingBuffer();

    ShmRingBuffer(const ShmRingBuffer&) = delete;
    ShmRingBuffer& operator=(const ShmRingBuffer&) = delete;
    ShmRingBuffer(ShmRingBuffer&& other) noexcept;
    ShmRingBuffer& operator=(ShmRingBuffer&& other) noexcept;

    /**
     * @brief Checks if the shared memory region was mapped and initialized successfully.
     */
    [[nodiscard]] bool isValid() const noexcept;

    /**
     * @brief Writes a message into the next available ring buffer slot without holding locks.
     *
     * Messages exceeding `maxMessageBytes()` are transparently staged to a temporary file
     * and referenced via `ShmSlot::FlagStagedFile`.
     *
     * @param message Raw payload span to write.
     * @param wasEmpty Optional out-parameter set to true if the ring buffer was empty prior to this push.
     * @param format Payload format (`Enveloped` or `Raw`) preserved when popping into `IngressFrame`.
     * @return true if written successfully; false if queue is full or staging fails.
     */
    bool push(
        Common::Compat::span<const std::byte> message,
        bool* wasEmpty = nullptr,
        ::Backend::PayloadFormat format = ::Backend::PayloadFormat::Enveloped,
        std::uint64_t timestampNs = 0);

    /**
     * @brief Writes an enveloped message (22-byte `EnvelopeHeader` + metadata + payload)
     *        into the ring buffer or staged file without intermediate heap allocation.
     */
    bool pushEnveloped(
        std::uint8_t version,
        ::Backend::ProtocolId protocol,
        std::uint64_t timestampNs,
        Common::Compat::span<const std::byte> metadata,
        Common::Compat::span<const std::byte> payload,
        bool* wasEmpty = nullptr);

    /**
     * @brief Pushes a `FlagStagedFile` slot referencing an existing staged file (zero copy / zero file write).
     */
    bool pushStagedRef(
        std::string_view stagedPath,
        std::size_t payloadSize,
        bool* wasEmpty = nullptr,
        ::Backend::PayloadFormat format = ::Backend::PayloadFormat::Raw);

    /**
     * @brief Lock-free transmission writing a batch of messages into reserved ring slots.
     *
     * @param messages Slices of messages to write.
     * @param wasEmpty Optional out-parameter set to true if the ring buffer was empty prior to this push.
     * @return Number of messages successfully written.
     */
    std::size_t pushBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages, bool* wasEmpty = nullptr);

    /**
     * @brief Vectorized zero-copy reception draining up to frames.size() messages from the ring buffer.
     *
     * Populates each `IngressFrame` with a zero-copy view pointing directly to `ShmSlot::payload`
     * and an attached `Lease` (`ShmSlotLease`) that releases the ring slot's sequence counter upon
     * handler settlement (or destruction).
     *
     * @param frames Target frame descriptors to populate with zero-copy views and settlement leases.
     * @param wasFull Optional out-parameter set to true if the ring buffer was completely full prior to this pop.
     * @return Number of messages successfully received.
     */
    std::size_t popBatch(
        Common::Compat::span<::Backend::IngressFrame> frames,
        bool* wasFull = nullptr);

    /**
     * @brief Populates @p frame with a zero-copy view and settlement lease for the next available ring slot.
     *
     * @param frame Target frame descriptor receiving the zero-copy view and settlement lease.
     * @param wasFull Optional out-parameter set to true if the ring buffer was completely full prior to this pop.
     * @return Number of bytes in the message, or 0 if queue is empty.
     */
    std::size_t popFrame(::Backend::IngressFrame& frame, bool* wasFull = nullptr);

    /**
     * @brief Releases a claimed ring slot back to producers and signals `notFullSync` if the ring was full.
     */
    void releaseSlot(ShmSlot& slot, std::uint64_t releaseSequence, bool notifyNotFull) noexcept;

    /**
     * @brief Returns the maximum payload size supported by this ring (inline or out-of-band slab).
     */
    [[nodiscard]] std::size_t maxMessageBytes() const noexcept { return m_slab.blockSize(); }

    /**
     * @brief Returns current number of unread messages in the ring buffer.
     */
    [[nodiscard]] std::size_t size() const noexcept;

    /**
     * @brief Checks if the ring buffer contains no unread messages.
     */
    [[nodiscard]] bool empty() const noexcept;

    /**
     * @brief Checks if the ring buffer has no free slots available.
     */
    [[nodiscard]] bool full() const noexcept;

    /**
     * @brief Resets read, write, and slot sequence indices to initial state.
     */
    void reset();

    /**
     * @brief Returns the path of the shared memory file.
     */
    [[nodiscard]] const std::string& getPath() const noexcept;

    /**
     * @brief Accessors for cross-process signaling sync blocks.
     */
    [[nodiscard]] ShmSyncBlock* notEmptySync() noexcept { return m_header ? &m_header->notEmptySync : nullptr; }
    [[nodiscard]] ShmSyncBlock* notFullSync() noexcept { return m_header ? &m_header->notFullSync : nullptr; }

    /**
     * @brief Tracks active producers sleeping on `notFullSync` so slab/slot releases wake them immediately.
     */
    void beginNotFullWait() noexcept
    {
        if (m_header) {
            m_header->notFullWaiters.fetch_add(1, std::memory_order_seq_cst);
        }
    }

    void endNotFullWait() noexcept
    {
        if (m_header) {
            m_header->notFullWaiters.fetch_sub(1, std::memory_order_release);
        }
    }

    /**
     * @brief Tracks active consumers sleeping on `notEmptySync` so producers wake them even if `wasEmpty` was false.
     */
    void beginNotEmptyWait() noexcept
    {
        if (m_header) {
            m_header->notEmptyWaiters.fetch_add(1, std::memory_order_seq_cst);
        }
    }

    void endNotEmptyWait() noexcept
    {
        if (m_header) {
            m_header->notEmptyWaiters.fetch_sub(1, std::memory_order_release);
        }
    }

    [[nodiscard]] bool hasNotEmptyWaiters() const noexcept
    {
        if (!m_header) {
            return false;
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return m_header->notEmptyWaiters.load(std::memory_order_relaxed) > 0;
    }

private:
    std::string m_path;
    int m_fd { -1 };
    void* m_mappedMemory { nullptr };
    std::size_t m_mappedSize { 0 };
    ShmHeader* m_header { nullptr };
    ShmSlot* m_slots { nullptr };
    ShmSlabAllocator m_slab;
    std::size_t m_capacity { 0 };
    std::vector<ShmSlotLease> m_slotLeases;
    std::atomic<bool> m_corrupted { false };
    std::atomic<uint64_t> m_invalidSlotCount { 0 };

    void mapMemory(std::size_t capacity);
    void unmapMemory();
    bool initializeOrValidateHeader(std::size_t capacity, bool isNewlyCreated);
    void logInvalidSlot(std::string_view message, std::size_t length, std::size_t capacity);
    [[nodiscard]] bool validateClaimedSlot(ShmSlot& slot, std::uint64_t pos, bool wasFull);
    [[nodiscard]] const std::byte* resolveSlotPayload(const ShmSlot& slot, std::uint32_t& outSlabIdx) const noexcept;
    [[nodiscard]] ShmSlot* claimNextReadSlot(std::uint64_t& outPos, std::size_t& outSlotIdx, bool& outWasFull) noexcept;
    std::size_t populateFrameFromClaimedSlot(
        ShmSlot& shmSlot,
        std::uint64_t pos,
        std::size_t slotIdx,
        bool slotWasFull,
        ::Backend::IngressFrame& frame);
    bool pushSegments(
        Common::Compat::span<const Common::Compat::span<const std::byte>> segments,
        std::size_t totalBytes,
        bool* wasEmpty,
        ::Backend::PayloadFormat format,
        std::uint64_t timestampNs);
};

} // namespace Proxy::Backend::Shm
