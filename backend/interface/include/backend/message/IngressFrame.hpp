#pragma once

#include "backend/memory/Lease.hpp"
#include "backend/memory/Settlement.hpp"
#include "backend/message/MessageView.hpp"
#include "backend/message/PayloadFormat.hpp"
#include "common/compat/Span.hpp"
#include "common/io/MappedFile.hpp"
#include "common/types/Variant.hpp"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <variant>
#include <vector>

namespace Common::Memory {
class BufferPool;
} // namespace Common::Memory

namespace Backend {

/**
 * @brief RAII backing for a frame backed directly by a `Common::Memory::BufferPool` block.
 *
 * Eliminates `Lease` function-pointer type erasure on the pooled ingress path; destroying,
 * resetting, or settling the frame returns the block directly to `pool`.
 */
struct PooledFrameBacking {
    Common::Compat::span<const std::byte> payload { };
    Common::Memory::BufferPool* pool { nullptr };
    std::uint32_t blockIndex { 0 };

    PooledFrameBacking() noexcept = default;
    PooledFrameBacking(
        Common::Compat::span<const std::byte> bytes,
        Common::Memory::BufferPool& ownerPool,
        std::uint32_t index) noexcept;
    PooledFrameBacking(PooledFrameBacking&& other) noexcept;
    PooledFrameBacking& operator=(PooledFrameBacking&& other) noexcept;
    PooledFrameBacking(const PooledFrameBacking&) = delete;
    PooledFrameBacking& operator=(const PooledFrameBacking&) = delete;
    ~PooledFrameBacking() noexcept;

    /**
     * @brief Releases the owned block back to `pool` if active.
     */
    void release() noexcept;
};

/**
 * @brief Backing for an externally pinned zero-copy frame (e.g. SHM slot, Vendor SDK, or static span)
 *        governed by an out-of-band `Lease`.
 */
struct LeasedFrameBacking {
    Common::Compat::span<const std::byte> payload { };
    Lease lease { };
};

/**
 * @brief Backing for an out-of-band memory-mapped file.
 *
 * Exposes the mapped file contents directly via `payload()` and optionally attaches
 * a `Lease` for transport-managed settlement/cleanup (e.g. unlinking a staged file).
 */
struct MappedFileFrameBacking {
    Common::Io::MappedFile file;
    Lease lease { };
};

/**
 * @brief Tagged ownership backing for an `IngressFrame`.
 */
using FrameBacking = Common::Types::Variant<std::monostate, PooledFrameBacking, LeasedFrameBacking, MappedFileFrameBacking>;

/**
 * @brief Cache-line-aligned (64-byte) zero-copy ingress message descriptor.
 *
 * Unifies transport reception, inter-thread SPSC/MPMC worker queue transport, and handler dispatch
 * into a single zero-copy representation backed by a tagged `FrameBacking` variant:
 * - `PooledFrameBacking`: Direct RAII `BufferPool` block ownership with zero `Lease` indirection.
 * - `LeasedFrameBacking`: Externally pinned slice (`ShmSlot`, `Vendor` SDK, or non-owning span) with `Lease`.
 * - `format()`: Indicates whether `payload()` is an `Enveloped` wire frame or a `Raw` payload.
 * - `resolveMessageView()`: Returns a `Backend::MessageView` for either `Raw` or `Enveloped` frames.
 */
class alignas(64) IngressFrame {
public:
    IngressFrame() noexcept;
    IngressFrame(IngressFrame&&) noexcept;
    IngressFrame& operator=(IngressFrame&&) noexcept;

    IngressFrame(const IngressFrame&) = delete;
    IngressFrame& operator=(const IngressFrame&) = delete;
    ~IngressFrame() noexcept;

    /**
     * @brief Resets the frame to empty, releasing any active backing or lease.
     */
    void reset() noexcept;

    /**
     * @brief Populates the frame with an externally pinned span, optional `Lease`, and payload format.
     */
    void assign(
        Common::Compat::span<const std::byte> bytes,
        Lease owner = { },
        PayloadFormat format = PayloadFormat::Enveloped) noexcept;

    /**
     * @brief Populates the frame with a `BufferPool`-backed block and payload format.
     */
    void assign(
        Common::Compat::span<const std::byte> bytes,
        Common::Memory::BufferPool& pool,
        std::uint32_t blockIndex,
        PayloadFormat format = PayloadFormat::Enveloped) noexcept;

    /**
     * @brief Populates the frame with an out-of-band `MappedFile`, optional `Lease`, and payload format.
     */
    void assign(
        Common::Io::MappedFile file,
        Lease owner = { },
        PayloadFormat format = PayloadFormat::Enveloped) noexcept;

    /**
     * @brief Populates the frame by taking heap ownership of @p payload via a `Lease`.
     * @return true on success, false if allocation fails.
     */
    bool assignOwned(
        std::vector<std::byte>&& payload,
        PayloadFormat format = PayloadFormat::Enveloped) noexcept;

    /**
     * @brief Settles the frame's ownership backing (returning pooled blocks to `BufferPool`,
     *        or settling external `Lease`s with `outcome`).
     */
    void settle(Settlement outcome) const noexcept;

    /**
     * @brief Convenience helper settling with `Settlement::Ack`.
     */
    void ack() const noexcept;

    /**
     * @brief Convenience helper settling with `Settlement::Reject`.
     */
    void reject() const noexcept;

    /**
     * @brief Settles an indexed batch of frames, coalescing `PooledFrameBacking` releases
     *        into a single `BufferPool::releaseBatch()` call per pool to minimize atomic contention.
     */
    static void settleBatch(
        Common::Compat::span<const IngressFrame> frames,
        Common::Compat::span<const std::size_t> indices,
        Common::Compat::span<const Settlement> outcomes) noexcept;

    /**
     * @brief Returns the populated read-only byte span.
     */
    [[nodiscard]] Common::Compat::span<const std::byte> payload() const noexcept;

    /**
     * @brief Returns the byte count of `payload()`.
     */
    [[nodiscard]] std::size_t size() const noexcept;

    /**
     * @brief Returns true if `payload()` is empty.
     */
    [[nodiscard]] bool empty() const noexcept;

    /**
     * @brief Returns how `payload()` must be interpreted (`Enveloped` or `Raw`).
     */
    [[nodiscard]] PayloadFormat format() const noexcept;

    /**
     * @brief Returns true if this frame holds an active backing (`PooledFrameBacking` or active `Lease`).
     */
    [[nodiscard]] bool isActive() const noexcept;

    /**
     * @brief Returns a reference to the underlying tagged `FrameBacking` variant.
     */
    [[nodiscard]] FrameBacking& backing() const noexcept;

    /**
     * @brief Sets the compact channel index identifying which registered input channel produced this frame.
     */
    void setChannelIndex(std::uint16_t channelIdx) noexcept;

    /**
     * @brief Returns the compact channel index identifying which input channel produced this frame.
     */
    [[nodiscard]] std::uint16_t channelIndex() const noexcept;

    /**
     * @brief Resolves the `MessageView` for this frame: wraps directly if `Raw`,
     *        or parses the 18-byte wire envelope if `Enveloped`.
     */
    [[nodiscard]] std::optional<MessageView> resolveMessageView() const noexcept;

private:
    mutable FrameBacking m_backing { };
    std::uint16_t m_channelIdx { 0 };
    PayloadFormat m_format { PayloadFormat::Enveloped };
};

static_assert(sizeof(IngressFrame) == 64, "IngressFrame must fit in a single 64-byte cache line");

} // namespace Backend
