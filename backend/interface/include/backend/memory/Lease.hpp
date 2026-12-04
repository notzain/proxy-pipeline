#pragma once

#include "backend/memory/Settlement.hpp"
#include "common/memory/ObserverPtr.hpp"
#include <string_view>
#include <type_traits>

namespace Backend {

/**
 * @brief Lightweight, move-only RAII token representing an unsettled message lease.
 *
 * Encapsulates a non-owning context pointer, a pointer to a static `Ops` dispatch table
 * (settler, optional deleter, and type tag), and an armed flag:
 * - `Ops::settler`: called on ack(), reject(), or release() to commit/abort the underlying
 *   transport message. Disarmed automatically after the first settlement or on disarm().
 * - `Ops::deleter`: optional cleanup callback invoked on destruction to recycle or free the
 *   context storage (e.g. returning a VendorRelayNode to its ObjectPool).
 * - `Ops::typeTag`: stable per-type address enabling type-safe origin downcasting via
 *   `tryAs<T>()` without exposing raw `void*` or function-pointer RTTI.
 *
 * Fits in 24 bytes with zero heap allocation so `IngressFrame` stays within a 64-byte cache line.
 */
class Lease {
public:
    using SettlerFn = void (*)(void*, Settlement) noexcept;
    using BatchSettlerFn = void (*)(void* const*, const Settlement*, std::size_t) noexcept;
    using DeleterFn = void (*)(void*) noexcept;
    using DescribeFn = std::string_view (*)(const void*) noexcept;

    /**
     * @brief Static dispatch table describing settlement, cleanup, origin type identity, and backing label.
     */
    struct Ops {
        SettlerFn settler { nullptr };
        DeleterFn deleter { nullptr };
        const void* typeTag { nullptr };
        DescribeFn describe { nullptr };
        BatchSettlerFn batchSettler { nullptr };
    };

    Lease() noexcept = default;

    /**
     * @brief Constructs a typed active Lease using a static `Ops` table for `T`.
     */
    template <
        typename T,
        SettlerFn Settler,
        DeleterFn Deleter = nullptr,
        DescribeFn Describe = nullptr,
        BatchSettlerFn BatchSettler = nullptr>
    [[nodiscard]] static Lease make(T* context) noexcept
    {
        static_assert(!std::is_void_v<T>, "Lease::make<T> requires a concrete non-void type");
        static const Ops kOps { Settler, Deleter, typeTag<T>(), Describe, BatchSettler };
        return Lease(static_cast<void*>(context), &kOps);
    }

    /**
     * @brief Constructs an active Lease from a context pointer and caller-owned static `Ops` table.
     */
    Lease(void* context, const Ops* ops) noexcept;

    ~Lease() noexcept;

    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;

    Lease(Lease&& other) noexcept;
    Lease& operator=(Lease&& other) noexcept;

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
     * @brief If armed and backed by a `batchSettler`, disarms this lease and returns its ops and context
     *        so `IngressFrame::settleBatch` can settle a contiguous run in one call.
     */
    [[nodiscard]] bool takeForBatchSettle(const Ops*& outOps, void*& outContext) noexcept
    {
        if (m_armed && m_context != nullptr && m_ops != nullptr && m_ops->batchSettler != nullptr) {
            outOps = m_ops;
            outContext = m_context;
            m_armed = false;
            return true;
        }
        return false;
    }

    /**
     * @brief Returns true if the lease still owns an unsettled message.
     */
    [[nodiscard]] bool active() const noexcept;
    explicit operator bool() const noexcept;

    /**
     * @brief Returns a static human-readable label describing the underlying transport backing
     *        (e.g. `"shm:tier1(inline)"`, `"shm:tier2(slab)"`, `"shm:tier3(staged)"`), or empty if unset.
     */
    [[nodiscard]] std::string_view describeBacking() const noexcept;

    /**
     * @brief Type-safe downcast returning a non-owning pointer to `T` if and only if
     *        this Lease was constructed via `Lease::make<T, ...>(...)`.
     */
    template <typename T>
    [[nodiscard]] Common::Memory::ObserverPtr<T> tryAs() const noexcept
    {
        if (m_context != nullptr && m_ops != nullptr && m_ops->typeTag == typeTag<T>()) {
            return Common::Memory::ObserverPtr<T>(static_cast<T*>(m_context));
        }
        return nullptr;
    }

private:
    template <typename T>
    static const void* typeTag() noexcept
    {
        static const char tag = 0;
        return &tag;
    }

    void* m_context { nullptr };
    const Ops* m_ops { nullptr };
    bool m_armed { false };
};

static_assert(sizeof(Lease) == 24, "Lease must remain 24 bytes so IngressFrame fits in 64 bytes");

} // namespace Backend
