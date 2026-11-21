#pragma once

#include "backend/memory/Lease.hpp"
#include "backend/message/MessageView.hpp"
#include "backend/message/PayloadFormat.hpp"
#include "common/compat/Span.hpp"
#include <cstddef>
#include <cstdint>
#include <optional>

namespace Backend {

/**
 * @brief Cache-line-aligned (64-byte) zero-copy ingress message descriptor.
 *
 * Unifies transport reception, inter-thread SPSC/MPMC worker queue transport, and handler dispatch
 * into a single zero-copy representation:
 * - `payload()`: Read-only byte span pointing directly to where the frame resides in memory
 *   (a `BufferPool` slab block, an mmap'd `ShmSlot`, an `InProc` slot, or a `Vendor` SDK buffer).
 * - `lease()`: Zero-allocation `Lease` (`SettlementToken`) that recycles or settles the underlying
 *   memory when the handler finishes processing the message.
 * - `format()`: Indicates whether `payload()` is an `Enveloped` wire frame or a `Raw` payload.
 * - `resolveMessageView()`: Returns a `Backend::MessageView` for either `Raw` or `Enveloped` frames.
 */
class alignas(64) IngressFrame {
public:
    IngressFrame() noexcept = default;
    IngressFrame(IngressFrame&&) noexcept = default;
    IngressFrame& operator=(IngressFrame&&) noexcept = default;

    IngressFrame(const IngressFrame&) = delete;
    IngressFrame& operator=(const IngressFrame&) = delete;
    ~IngressFrame() = default;

    /**
     * @brief Resets the frame to empty, releasing any active lease.
     */
    void reset() noexcept;

    /**
     * @brief Populates the frame with a read-only payload span, its ownership lease, and payload format.
     */
    void assign(
        Common::Compat::span<const std::byte> bytes,
        Lease owner = { },
        PayloadFormat format = PayloadFormat::Enveloped) noexcept;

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
     * @brief Returns the mutable ownership lease so the dispatcher can move it out for settlement.
     */
    [[nodiscard]] Lease& lease() const noexcept;

    /**
     * @brief Returns true if an active settlement lease is attached to this frame.
     */
    [[nodiscard]] bool hasLease() const noexcept;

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
     *        or parses the 16-byte wire envelope if `Enveloped`.
     */
    [[nodiscard]] std::optional<MessageView> resolveMessageView() const noexcept;

private:
    Common::Compat::span<const std::byte> m_payload { };
    mutable Lease m_lease { };
    std::uint16_t m_channelIdx { 0 };
    PayloadFormat m_format { PayloadFormat::Enveloped };
};

static_assert(sizeof(IngressFrame) == 64, "IngressFrame must fit in a single 64-byte cache line");

} // namespace Backend
