#pragma once

#include "backend/memory/Settlement.hpp"

namespace Backend {

/**
 * @brief Move-only, zero-allocation out-of-band ownership of one transport-owned in-flight message.
 *
 * A Lease travels next to the received bytes (never inside them) and is settled exactly once via a
 * flat pointer-based callback (`SettlerFn`) and optional cleanup callback (`DeleterFn`), eliminating
 * per-message heap allocations on the hot path.
 *
 * Destroying an unsettled lease settles with Settlement::Release (and runs DeleterFn if provided),
 * so an exception, shutdown, or forgotten settlement never silently loses or leaks a message/buffer.
 */
class Lease {
public:
    using SettlerFn = void (*)(void* context, Settlement outcome) noexcept;
    using DeleterFn = void (*)(void* context) noexcept;

    constexpr Lease() noexcept = default;

    /**
     * @brief Constructs an active lease wrapping @p context.
     *
     * @param context Opaque pointer to the transport-specific state (e.g. BlockLease*, ShmSlotLease*, VendorRelayNode*).
     * @param settler Callback invoked exactly once upon settlement.
     * @param deleter Optional callback invoked when the lease is destroyed (e.g. recycling to a pool).
     */
    Lease(
        void* context,
        SettlerFn settler,
        DeleterFn deleter = nullptr) noexcept;

    Lease(Lease&& other) noexcept;
    Lease& operator=(Lease&& other) noexcept;
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;

    /**
     * @brief Releases the message for redelivery (Settlement::Release) and invokes DeleterFn if still active.
     */
    ~Lease() noexcept;

    /**
     * @brief Settles with the given outcome. No-op if empty or already settled.
     */
    void settle(Settlement outcome) noexcept;

    void ack() noexcept;
    void reject() noexcept;
    void release() noexcept;

    /**
     * @brief Disarms the settler so post-processing does not settle (finalize/drop) the message.
     */
    void disarm() noexcept;

    /**
     * @brief Returns true if the lease still owns an unsettled message.
     */
    [[nodiscard]] bool active() const noexcept;
    explicit operator bool() const noexcept;

    /**
     * @brief Returns the raw context pointer (non-owning).
     */
    [[nodiscard]] void* context() const noexcept;

    /**
     * @brief Returns the settler callback function pointer (non-owning), used for origin verification.
     */
    [[nodiscard]] SettlerFn settler() const noexcept;

private:
    void* m_context { nullptr };
    SettlerFn m_settler { nullptr };
    DeleterFn m_deleter { nullptr };
};

} // namespace Backend
