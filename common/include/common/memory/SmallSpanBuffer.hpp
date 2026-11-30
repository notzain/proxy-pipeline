#pragma once

#include "common/compat/Span.hpp"
#include <algorithm>
#include <cstddef>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

namespace Common::Memory {

/**
 * @brief High-performance stack-allocated container with dynamic heap spillover for small span buffers.
 *
 * Designed to eliminate heap allocations for typical message batch sizes (e.g., <= 64 messages)
 * during vectorized ingress and egress processing, while gracefully spilling to heap if a jumbo
 * batch exceeds the inline stack capacity.
 *
 * Inline storage uses uninitialized aligned raw bytes so only the requested `count` elements are
 * constructed (and zero inline elements are constructed when spilling to the heap).
 *
 * @tparam T Element type (typically `Common::Compat::span<const std::byte>`).
 * @tparam InlineCapacity Maximum number of elements to store inline on the stack (defaults to 64).
 */
template <typename T = Common::Compat::span<const std::byte>, std::size_t InlineCapacity = 64>
class SmallSpanBuffer {
public:
    static_assert(InlineCapacity > 0, "SmallSpanBuffer InlineCapacity must be greater than zero");

    /**
     * @brief Constructs a SmallSpanBuffer with `count` value-initialized elements.
     *
     * @param count Number of elements to allocate.
     */
    explicit SmallSpanBuffer(std::size_t count)
        : m_capacity(count)
    {
        if (count == 0) {
            m_data = nullptr;
            return;
        }
        if (count > InlineCapacity) {
            m_heap.resize(count);
            m_data = m_heap.data();
        } else {
            m_data = inlineData();
            std::size_t constructed = 0;
            try {
                for (; constructed < count; ++constructed) {
                    ::new (static_cast<void*>(m_data + constructed)) T();
                }
            } catch (...) {
                destroyRange(m_data, constructed);
                m_capacity = 0;
                m_data = nullptr;
                throw;
            }
        }
    }

    ~SmallSpanBuffer()
    {
        destroyInline();
    }

    SmallSpanBuffer(const SmallSpanBuffer&) = delete;
    SmallSpanBuffer& operator=(const SmallSpanBuffer&) = delete;

    /**
     * @brief Moves elements from @p other, rebinding `m_data` safely for both inline and heap storage.
     */
    SmallSpanBuffer(SmallSpanBuffer&& other) noexcept(std::is_nothrow_move_constructible_v<T>)
    {
        moveFrom(std::move(other));
    }

    /**
     * @brief Move-assigns from @p other, destroying any existing inline elements and rebinding `m_data`.
     */
    SmallSpanBuffer& operator=(SmallSpanBuffer&& other) noexcept(std::is_nothrow_move_constructible_v<T>)
    {
        if (this != &other) {
            destroyInline();
            m_heap.clear();
            m_capacity = 0;
            m_data = nullptr;
            moveFrom(std::move(other));
        }
        return *this;
    }

    [[nodiscard]] T* data() noexcept { return m_data; }
    [[nodiscard]] const T* data() const noexcept { return m_data; }

    [[nodiscard]] T& operator[](std::size_t idx) noexcept { return m_data[idx]; }
    [[nodiscard]] const T& operator[](std::size_t idx) const noexcept { return m_data[idx]; }

    [[nodiscard]] std::size_t size() const noexcept { return m_capacity; }
    [[nodiscard]] std::size_t capacity() const noexcept { return m_capacity; }

    [[nodiscard]] Common::Compat::span<T> span() noexcept
    {
        return Common::Compat::span<T>(m_data, m_capacity);
    }

    [[nodiscard]] Common::Compat::span<T> span(std::size_t count) noexcept
    {
        return Common::Compat::span<T>(m_data, std::min(count, m_capacity));
    }

    [[nodiscard]] Common::Compat::span<const T> span() const noexcept
    {
        return Common::Compat::span<const T>(m_data, m_capacity);
    }

    [[nodiscard]] Common::Compat::span<const T> span(std::size_t count) const noexcept
    {
        return Common::Compat::span<const T>(m_data, std::min(count, m_capacity));
    }

    [[nodiscard]] Common::Compat::span<const T> constSpan() const noexcept
    {
        return Common::Compat::span<const T>(m_data, m_capacity);
    }

    [[nodiscard]] auto begin() noexcept { return m_data; }
    [[nodiscard]] auto end() noexcept { return m_data + m_capacity; }
    [[nodiscard]] auto begin() const noexcept { return m_data; }
    [[nodiscard]] auto end() const noexcept { return m_data + m_capacity; }

private:
    [[nodiscard]] T* inlineData() noexcept
    {
        return std::launder(reinterpret_cast<T*>(m_inlineStorage));
    }

    [[nodiscard]] bool usesInline() const noexcept
    {
        return m_capacity > 0 && m_capacity <= InlineCapacity;
    }

    static void destroyRange(T* ptr, std::size_t count) noexcept
    {
        if constexpr (!std::is_trivially_destructible_v<T>) {
            for (std::size_t i = count; i > 0; --i) {
                ptr[i - 1].~T();
            }
        }
    }

    void destroyInline() noexcept
    {
        if (usesInline()) {
            destroyRange(m_data, m_capacity);
        }
    }

    void moveFrom(SmallSpanBuffer&& other) noexcept(std::is_nothrow_move_constructible_v<T>)
    {
        if (other.m_capacity == 0) {
            m_capacity = 0;
            m_data = nullptr;
            return;
        }
        if (other.m_capacity > InlineCapacity) {
            m_heap = std::move(other.m_heap);
            m_capacity = other.m_capacity;
            m_data = m_heap.data();
            other.m_capacity = 0;
            other.m_data = nullptr;
            return;
        }

        // Inline storage: move-construct each element into our own inline buffer so m_data
        // never dangles at `other`'s stack storage.
        T* dst = inlineData();
        T* src = other.m_data;
        if constexpr (std::is_nothrow_move_constructible_v<T>) {
            for (std::size_t i = 0; i < other.m_capacity; ++i) {
                ::new (static_cast<void*>(dst + i)) T(std::move(src[i]));
            }
        } else {
            std::size_t moved = 0;
            try {
                for (; moved < other.m_capacity; ++moved) {
                    ::new (static_cast<void*>(dst + moved)) T(std::move(src[moved]));
                }
            } catch (...) {
                destroyRange(dst, moved);
                throw;
            }
        }
        other.destroyInline();
        m_capacity = other.m_capacity;
        m_data = dst;
        other.m_capacity = 0;
        other.m_data = nullptr;
    }

    std::size_t m_capacity { 0 };
    alignas(T) std::byte m_inlineStorage[sizeof(T) * InlineCapacity];
    std::vector<T> m_heap;
    T* m_data { nullptr };
};

} // namespace Common::Memory
