#pragma once

#include "backend/memory/Lease.hpp"
#include "backend/message/EnvelopeHeader.hpp"
#include "backend/message/EnvelopeView.hpp"
#include "backend/message/MetadataTraits.hpp"
#include "backend/message/ProtocolId.hpp"
#include "common/compat/Span.hpp"
#include "common/memory/Borrow.hpp"
#include "common/memory/ObserverPtr.hpp"
#include "common/types/Variant.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <type_traits>
#include <vector>

namespace Backend {

/**
 * @brief Non-owning view of a bare or rebound application payload without a pre-packed wire envelope.
 */
struct RawMessageView {
    Common::Compat::span<const std::byte> payload { };
    Common::Compat::span<const std::byte> metadata { };
    std::uint64_t timestampNs { 0 };
    ProtocolId protocol { RawProtocol };
    std::uint8_t version { EnvelopeVersion };
};

/**
 * @brief Uniform zero-copy, non-owning view over an in-flight message, whether enveloped or raw.
 *
 * Internally backed by an explicit sum type (`Common::Types::Variant<EnvelopeView, RawMessageView>`):
 * - `EnvelopeView`: Complete, validated wire envelope (`isEnveloped() == true`).
 * - `RawMessageView`: Bare application payload or rebound view (`isEnveloped() == false`).
 *
 * Also provides protocol-agnostic static wire format packing helpers (`pack`, `packRaw`, `packInto`).
 */
class MessageView {
public:
    using VariantType = Common::Types::Variant<EnvelopeView, RawMessageView>;

    /**
     * @brief Parses and validates an envelope from a raw Proxy binary envelope buffer.
     *
     * @param buffer Non-owning view of raw bytes received from an IPC channel.
     * @return `std::optional<MessageView>` holding an `EnvelopeView` if valid, or `std::nullopt`.
     */
    static std::optional<MessageView> from(Common::Compat::span<const std::byte> buffer) noexcept;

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
     * @brief Packs an unadorned/raw application payload (RawProtocol, empty metadata).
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

    /**
     * @brief Returns a non-allocating `MessageView` (`RawMessageView`) referencing @p newPayload while
     *        preserving this message's protocol, metadata, timestamp, version, and attached `Lease`.
     */
    [[nodiscard]] MessageView withPayload(Common::Compat::span<const std::byte> newPayload) const noexcept;

    /**
     * @brief Returns true if this view holds a complete, validated `EnvelopeView`.
     */
    [[nodiscard]] bool isEnveloped() const noexcept;

    /**
     * @brief Returns the underlying `EnvelopeView` if enveloped, or `std::nullopt` otherwise.
     */
    [[nodiscard]] std::optional<EnvelopeView> asEnvelope() const noexcept;

    /**
     * @brief Returns the underlying sum type (`Variant<EnvelopeView, RawMessageView>`).
     */
    [[nodiscard]] const VariantType& view() const noexcept;

    MessageView() noexcept = default;

    /**
     * @brief Constructs an enveloped `MessageView` from a validated `EnvelopeView`.
     */
    MessageView(EnvelopeView envelope) noexcept;

    /**
     * @brief Constructs a raw `MessageView` from explicit payload and optional metadata/timestamp/protocol.
     */
    explicit MessageView(
        Common::Compat::span<const std::byte> payload,
        Common::Compat::span<const std::byte> rawBuffer = { },
        std::uint64_t timestampNs = 0,
        ProtocolId protocol = RawProtocol,
        Common::Compat::span<const std::byte> metadata = { }) noexcept;

    [[nodiscard]] Common::Compat::span<const std::byte> payload() const noexcept;

    /**
     * @brief Returns the complete wire frame if enveloped, or the raw payload bytes otherwise.
     */
    [[nodiscard]] Common::Compat::span<const std::byte> rawBuffer() const noexcept;

    [[nodiscard]] Common::Compat::span<const std::byte> metadata() const noexcept;

    [[nodiscard]] ProtocolId protocol() const noexcept;

    [[nodiscard]] std::uint64_t timestampNs() const noexcept;

    [[nodiscard]] std::uint8_t version() const noexcept;

    /**
     * @brief Binds the in-flight transport lease associated with this message view.
     */
    void attachLease(Common::Memory::Borrow<Lease> lease) noexcept;

    /**
     * @brief Returns a non-owning observer pointer to the attached active `Lease`, if present.
     */
    [[nodiscard]] Common::Memory::ObserverPtr<Lease> token() const noexcept;

    /**
     * @brief Deserializes protocol metadata `T` safely by value without unaligned pointer casts.
     */
    template <typename T>
    [[nodiscard]] std::optional<T> getMetadata() const noexcept
    {
        static_assert(MetadataTraits<T>::isRegistered, "Metadata type T must specialize Backend::MetadataTraits<T>");
        static_assert(std::is_trivially_copyable_v<T>, "Metadata type T must be trivially copyable");
        if (auto env = m_view.get<EnvelopeView>()) {
            return env->get().getMetadata<T>();
        }
        const auto& raw = m_view.get<RawMessageView>()->get();
        if (raw.protocol != MetadataTraits<T>::protocol || raw.metadata.size() < sizeof(T)) {
            return std::nullopt;
        }
        T out { };
        std::memcpy(&out, raw.metadata.data(), sizeof(T));
        return out;
    }

private:
    MessageView(RawMessageView raw) noexcept;

    VariantType m_view { RawMessageView { } };
    Common::Memory::ObserverPtr<Lease> m_lease { };
};

} // namespace Backend
