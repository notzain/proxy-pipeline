#pragma once

#include "ShmStagedFileLease.hpp"
#include "backend/message/IngressFrame.hpp"
#include "backend/message/MessageView.hpp"
#include "backend/message/PayloadFormat.hpp"
#include "common/compat/Span.hpp"
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace Proxy::Backend::Shm {

/**
 * @brief Descriptor stored inline inside `ShmSlot::payload` when `flags` has `FlagStagedFile`.
 *
 * Followed immediately by `pathLength` path bytes and a NUL terminator.
 */
struct StagedSlotHeader {
    std::uint64_t fileSize { 0 };
    std::uint16_t pathLength { 0 };
    std::uint8_t format { 0 };
    std::uint8_t reserved { 0 };
};

/**
 * @brief Result of staging an oversized (>64 KB) payload into Tier-3 file-backed shared storage.
 */
struct StagedWriteResult {
    std::string path;
    StagedFileHeader* pooledHeader { nullptr }; ///< Non-null when backed by a reusable pool slot.

    [[nodiscard]] bool isValid() const noexcept { return !path.empty(); }
};

/**
 * @brief RAII reference acquired on an existing staged file for zero-copy multi-hop forwarding.
 *
 * Increments `StagedFileHeader::refCount` on acquisition. If `commit()` is not called before
 * destruction (e.g. ring push failed), the destructor decrements `refCount` and unlinks the
 * file only when `FlagPooled` is NOT set.
 */
class StagedPassthroughRef {
public:
    StagedPassthroughRef() noexcept = default;
    StagedPassthroughRef(
        std::string_view path,
        std::size_t mappedSize,
        ::Backend::PayloadFormat format,
        StagedFileHeader* header) noexcept;
    ~StagedPassthroughRef() noexcept;

    StagedPassthroughRef(const StagedPassthroughRef&) = delete;
    StagedPassthroughRef& operator=(const StagedPassthroughRef&) = delete;
    StagedPassthroughRef(StagedPassthroughRef&& other) noexcept;
    StagedPassthroughRef& operator=(StagedPassthroughRef&& other) noexcept;

    [[nodiscard]] bool isValid() const noexcept { return m_header != nullptr; }
    [[nodiscard]] std::string_view path() const noexcept { return m_path; }
    [[nodiscard]] std::size_t mappedSize() const noexcept { return m_mappedSize; }
    [[nodiscard]] ::Backend::PayloadFormat format() const noexcept { return m_format; }

    /**
     * @brief Transfers the acquired reference to the downstream ring slot.
     */
    void commit() noexcept { m_header = nullptr; }

private:
    void release() noexcept;

    std::string_view m_path;
    std::size_t m_mappedSize { 0 };
    ::Backend::PayloadFormat m_format { ::Backend::PayloadFormat::Raw };
    StagedFileHeader* m_header { nullptr };
};

/**
 * @brief Tier-3 out-of-band file staging store for SHM payloads exceeding `ShmSlabAllocator::blockSize()`.
 *
 * Encapsulates:
 * - Reusable process-local pooled staged files (`shm_pool_<pid>_<idx>.bin`, up to 4 MB) to avoid
 *   repeated file creation/unlinking under occasional large-message bursts.
 * - One-off staged files (`shm_stage_<pid>_<id>.bin`) for payloads > 4 MB or pool exhaustion.
 * - Process-local consumer `MAP_SHARED` cache for pooled files.
 * - Zero-copy cross-process refcounted passthrough across SHM hops.
 */
class ShmStagedStore {
public:
    /**
     * @brief Stages scatter-gather @p segments into a pooled or one-off staged file.
     *
     * @param totalDataSize Sum of bytes across @p segments.
     * @param segments Scatter-gather payload slices (e.g. envelope header + metadata + payload).
     * @param timestampNs Message timestamp (0 resolves to current UTC epoch ns).
     * @param maxSlotPayloadBytes Maximum bytes available in `ShmSlot::payload` for `StagedSlotHeader` + path.
     * @return Valid `StagedWriteResult` on success, or empty result on failure.
     */
    static StagedWriteResult stage(
        std::size_t totalDataSize,
        Common::Compat::span<const Common::Compat::span<const std::byte>> segments,
        std::uint64_t timestampNs,
        std::size_t maxSlotPayloadBytes);

    /**
     * @brief Releases/unlinks a staged file when pushing its descriptor into the SHM ring fails.
     */
    static void abortStage(const StagedWriteResult& staged) noexcept;

    /**
     * @brief Maps a staged file referenced by a ring slot and populates @p frame with a refcounted lease.
     *
     * @param ringSlotLease Optional SHM ring slot lease whose settlement is deferred until @p frame
     *        is settled, preserving the descriptor in SHM for crash recovery.
     * @return Number of mapped payload bytes on success, or 0 on validation/mapping failure.
     */
    static std::size_t openFrame(
        std::string stagedPath,
        std::size_t mappedSize,
        ::Backend::PayloadFormat format,
        ::Backend::IngressFrame& frame,
        ::Backend::Lease ringSlotLease = { });

    /**
     * @brief Returns true if @p message carries a `ShmStagedFileLease` token.
     */
    [[nodiscard]] static bool isStagedRef(const ::Backend::MessageView& message) noexcept;

    /**
     * @brief Attempts to acquire an RAII passthrough reference if @p message is backed by an
     *        unmodified staged file (`payload()` matches the staged slice).
     */
    [[nodiscard]] static StagedPassthroughRef tryAcquirePassthrough(const ::Backend::MessageView& message) noexcept;
};

} // namespace Proxy::Backend::Shm
