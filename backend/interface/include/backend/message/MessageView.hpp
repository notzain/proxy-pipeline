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
        const auto meta = metadata();
        if (protocol() != MetadataTraits<T>::protocol || meta.size() < sizeof(T)) {
            return std::nullopt;
        }
        T out { };
        std::memcpy(&out, meta.data(), sizeof(T));
        return out;
    }

private:
    MessageView(RawMessageView raw) noexcept;

    VariantType m_view { RawMessageView { } };
    Common::Memory::ObserverPtr<Lease> m_lease { };
};

} // namespace Backend
