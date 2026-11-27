#pragma once

#include "backend/message/EnvelopeHeader.hpp"
#include "backend/message/MetadataTraits.hpp"
#include "backend/message/ProtocolId.hpp"
#include "common/compat/Span.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <type_traits>

namespace Backend {

/**
 * @brief Zero-copy, non-owning view over a complete, validated Proxy binary envelope frame.
 *
 * Guaranteed valid by construction via `EnvelopeView::from()`:
 * - `frame()` spans the full wire frame (`EnvelopeHeader` + metadata + payload).
 * - `metadata()` spans the protocol metadata bytes.
 * - `payload()` spans the application payload bytes.
 */
class EnvelopeView {
public:
    /**
     * @brief Parses and validates an envelope from a raw Proxy binary envelope buffer.
     *
     * @param buffer Non-owning view of raw bytes received from an IPC channel.
     * @return Valid `EnvelopeView` if the frame is within `MaxEnvelopeFrameBytes` and its
     *         declared lengths exactly match `buffer.size()`, or `std::nullopt`.
     */
    [[nodiscard]] static std::optional<EnvelopeView> from(Common::Compat::span<const std::byte> buffer) noexcept;

    /**
     * @brief Parses and validates an envelope from a large out-of-band buffer (e.g. `MappedFileFrameBacking`)
     *        without enforcing `MaxEnvelopeFrameBytes`.
     */
    [[nodiscard]] static std::optional<EnvelopeView> fromUnbounded(Common::Compat::span<const std::byte> buffer) noexcept;

    /**
     * @brief Returns the complete wire frame (Header + Metadata + Payload).
     */
    [[nodiscard]] Common::Compat::span<const std::byte> frame() const noexcept;

    /**
     * @brief Returns the protocol metadata byte span.
     */
    [[nodiscard]] Common::Compat::span<const std::byte> metadata() const noexcept;

    /**
     * @brief Returns the application payload byte span.
     */
    [[nodiscard]] Common::Compat::span<const std::byte> payload() const noexcept;

    /**
     * @brief Returns the transport protocol identifier.
     */
    [[nodiscard]] ProtocolId protocol() const noexcept;

    /**
     * @brief Returns the ingress timestamp in nanoseconds.
     */
    [[nodiscard]] std::uint64_t timestampNs() const noexcept;

    /**
     * @brief Returns the wire envelope format version.
     */
    [[nodiscard]] std::uint8_t version() const noexcept;

    /**
     * @brief Deserializes protocol metadata `T` safely by value without unaligned pointer casts.
     *
     * Verifies both the protocol identifier via `MetadataTraits<T>` and the metadata size.
     */
    template <typename T>
    [[nodiscard]] std::optional<T> getMetadata() const noexcept
    {
        static_assert(MetadataTraits<T>::isRegistered, "Metadata type T must specialize Backend::MetadataTraits<T>");
        static_assert(std::is_trivially_copyable_v<T>, "Metadata type T must be trivially copyable");
        if (m_protocol != MetadataTraits<T>::protocol || m_metadataLength < sizeof(T)) {
            return std::nullopt;
        }
        T out { };
        std::memcpy(&out, m_frameData + sizeof(EnvelopeHeader), sizeof(T));
        return out;
    }

private:
    [[nodiscard]] static std::optional<EnvelopeView> parse(
        Common::Compat::span<const std::byte> buffer,
        bool enforceMaxFrameBytes) noexcept;

    EnvelopeView(
        const std::byte* frameData,
        std::uint64_t timestampNs,
        std::uint64_t payloadLength,
        std::uint16_t metadataLength,
        ProtocolId protocol,
        std::uint8_t version) noexcept;

    const std::byte* m_frameData { nullptr };
    std::uint64_t m_timestampNs { 0 };
    std::uint64_t m_payloadLength { 0 };
    std::uint16_t m_metadataLength { 0 };
    ProtocolId m_protocol { RawProtocol };
    std::uint8_t m_version { EnvelopeVersion };
};

} // namespace Backend
