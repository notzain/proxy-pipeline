#pragma once

#include "backend/memory/Lease.hpp"
#include "backend/message/PayloadFormat.hpp"
#include "common/compat/Span.hpp"
#include "common/memory/BufferSlice.hpp"
#include <cstddef>
#include <optional>

namespace Backend {

/**
 * @brief Cohesive target buffer, received byte counter, pooled slice, and ownership lease for vectorized batch ingress.
 *
 * A slot operates in one of three storage modes:
 * - **Scratch / Caller Buffer** (`bindScratch`): writes into a caller-supplied `buffer` span.
 * - **Pooled Slice** (`bindSlice`): writes directly into an owned `Common::Memory::BufferSlice` from a `BufferPool`,
 *   allowing zero-copy transfer (`takeSlice()`) into a worker `MessageTask`.
 * - **Leased** (`prepareForLease` -> `assignLeased`): no writable buffer is bound (`wantsLease() == true`);
 *   the transport exposes externally owned read-only payload memory whose lifetime is bound to `lease`.
 */
struct BufferSlot {
    Common::Compat::span<std::byte> buffer { };
    std::size_t size { 0 };
    Lease lease { };

    BufferSlot() noexcept = default;

    /**
     * @brief Constructs a written-mode slot targeting @p target.
     */
    BufferSlot(Common::Compat::span<std::byte> target, std::size_t filled = 0) noexcept;

    BufferSlot(BufferSlot&&) noexcept = default;
    BufferSlot& operator=(BufferSlot&&) noexcept = default;

    /**
     * @brief Resets the slot to the empty state, releasing any attached lease or pooled slice.
     */
    void reset() noexcept;

    /**
     * @brief Binds a caller-owned writable scratch buffer span for written-mode reception.
     */
    void bindScratch(Common::Compat::span<std::byte> target) noexcept;

    /**
     * @brief Binds a pooled BufferSlice as the slot's writable destination buffer for zero-copy handoff.
     */
    void bindSlice(Common::Memory::BufferSlice slice) noexcept;

    /**
     * @brief Prepares the slot for zero-copy leased reception (no writable buffer bound).
     */
    void prepareForLease() noexcept;

    /**
     * @brief Returns true if the slot was prepared for zero-copy leased reception (no target write buffer bound).
     */
    [[nodiscard]] bool wantsLease() const noexcept;

    /**
     * @brief Returns true if the slot currently owns a pooled BufferSlice.
     */
    [[nodiscard]] bool hasSlice() const noexcept;

    /**
     * @brief Moves the owned BufferSlice out of the slot, resized to the received `size`.
     */
    [[nodiscard]] Common::Memory::BufferSlice takeSlice() noexcept;

    /**
     * @brief Switches the slot to leased mode, exposing @p view (owned by @p owner) with the given payload @p format.
     */
    void assignLeased(
        Common::Compat::span<const std::byte> view,
        Lease owner,
        PayloadFormat format = PayloadFormat::Raw) noexcept;

    /**
     * @brief Returns true if the slot references leased external memory rather than `buffer`.
     */
    [[nodiscard]] bool isLeased() const noexcept;

    /**
     * @brief Returns how the populated bytes must be interpreted (`Raw` or `Enveloped`).
     */
    [[nodiscard]] PayloadFormat format() const noexcept;

    /**
     * @brief Returns a non-owning span over the populated bytes (leased view or filled prefix of `buffer`).
     */
    [[nodiscard]] Common::Compat::span<const std::byte> filledSpan() const noexcept;

private:
    std::optional<Common::Memory::BufferSlice> m_slice { };
    Common::Compat::span<const std::byte> m_leasedView { };
    bool m_leased { false };
    PayloadFormat m_leasedFormat { PayloadFormat::Raw };
};

} // namespace Backend
