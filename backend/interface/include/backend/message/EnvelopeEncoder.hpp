#pragma once

#include "backend/message/MessageView.hpp"
#include "backend/message/MetadataTraits.hpp"
#include "backend/message/ProtocolId.hpp"
#include "common/compat/Span.hpp"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>
#include <vector>

namespace Backend {

/**
 * @brief Protocol-agnostic wire envelope serializer for Proxy binary frames.
 *
 * Separates heap-allocating and buffer-writing envelope serialization from the
 * read-only, non-owning `MessageView` type.
 */
struct EnvelopeEncoder {
    /**
     * @brief Constructs a serialized binary envelope containing metadata and application payload.
     */
    static std::optional<std::vector<std::byte>> pack(
        ProtocolId protocol,
        Common::Compat::span<const std::byte> metadata,
        Common::Compat::span<const std::byte> payload,
        std::uint64_t timestampNs = 0);

    /**
     * @brief Packs a strongly-typed protocol metadata struct `T` (registered via `MetadataTraits<T>`)
     *        together with an application payload.
     */
    template <typename T>
    static std::optional<std::vector<std::byte>> pack(
        const T& metadata,
        Common::Compat::span<const std::byte> payload,
        std::uint64_t timestampNs = 0)
    {
        static_assert(MetadataTraits<T>::isRegistered, "Metadata type T must specialize Backend::MetadataTraits<T>");
        static_assert(std::is_trivially_copyable_v<T>, "Metadata type T must be trivially copyable");
        return pack(
            MetadataTraits<T>::protocol,
            Common::Compat::span<const std::byte>(reinterpret_cast<const std::byte*>(&metadata), sizeof(T)),
            payload,
            timestampNs);
    }

    /**
     * @brief Packs an unadorned/raw application payload (`RawProtocol`, empty metadata).
     */
    static std::optional<std::vector<std::byte>> packRaw(
        Common::Compat::span<const std::byte> payload,
        std::uint64_t timestampNs = 0);

    /**
     * @brief Serializes an envelope directly into a pre-allocated buffer without heap allocation.
     */
    static std::size_t packInto(
        Common::Compat::span<std::byte> destination,
        ProtocolId protocol,
        Common::Compat::span<const std::byte> metadata,
        Common::Compat::span<const std::byte> payload,
        std::uint64_t timestampNs = 0);

    /**
     * @brief Serializes a strongly-typed metadata struct `T` and payload directly into a pre-allocated buffer.
     */
    template <typename T>
    static std::size_t packInto(
        Common::Compat::span<std::byte> destination,
        const T& metadata,
        Common::Compat::span<const std::byte> payload,
        std::uint64_t timestampNs = 0)
    {
        static_assert(MetadataTraits<T>::isRegistered, "Metadata type T must specialize Backend::MetadataTraits<T>");
        static_assert(std::is_trivially_copyable_v<T>, "Metadata type T must be trivially copyable");
        return packInto(
            destination,
            MetadataTraits<T>::protocol,
            Common::Compat::span<const std::byte>(reinterpret_cast<const std::byte*>(&metadata), sizeof(T)),
            payload,
            timestampNs);
    }

    /**
     * @brief Constructs a new serialized binary envelope reusing @p view's metadata and timestamp with @p newPayload.
     */
    static std::optional<std::vector<std::byte>> withPayload(
        const MessageView& view,
        Common::Compat::span<const std::byte> newPayload);
};

} // namespace Backend
