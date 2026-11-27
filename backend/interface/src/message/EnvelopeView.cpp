#include "backend/message/EnvelopeView.hpp"
#include "EnvelopeHeaderInternal.hpp"
#include "common/io/WireFormat.hpp"

namespace Backend {

EnvelopeView::EnvelopeView(
    const std::byte* frameData,
    std::uint64_t timestampNs,
    std::uint64_t payloadLength,
    std::uint16_t metadataLength,
    ProtocolId protocol,
    std::uint8_t version) noexcept
    : m_frameData(frameData)
    , m_timestampNs(timestampNs)
    , m_payloadLength(payloadLength)
    , m_metadataLength(metadataLength)
    , m_protocol(protocol)
    , m_version(version)
{
}

std::optional<EnvelopeView> EnvelopeView::parse(
    Common::Compat::span<const std::byte> buffer,
    bool enforceMaxFrameBytes) noexcept
{
    if (buffer.size() < sizeof(EnvelopeHeader)
        || (enforceMaxFrameBytes && buffer.size() > MaxEnvelopeFrameBytes)) {
        return std::nullopt;
    }

    const std::byte* data = buffer.data();
    const std::uint16_t magic = Common::IO::Wire::readUint16Be(data);
    const std::uint8_t version = static_cast<std::uint8_t>(data[2]);
    if (magic != EnvelopeMagic || version < Detail::MinSupportedEnvelopeVersion || version > Detail::MaxSupportedEnvelopeVersion) {
        return std::nullopt;
    }

    const ProtocolId protocol { static_cast<std::uint8_t>(data[3]) };
    const std::uint16_t metadataLength = Common::IO::Wire::readUint16Be(data + 4);
    const std::uint64_t payloadLength = Common::IO::Wire::readUint64Be(data + 6);
    const std::uint64_t timestampNs = Common::IO::Wire::readUint64Be(data + 14);

    if (enforceMaxFrameBytes && !Detail::isEnvelopeSizeValid(metadataLength, payloadLength)) {
        return std::nullopt;
    }

    const std::size_t headerAndMeta = sizeof(EnvelopeHeader) + static_cast<std::size_t>(metadataLength);
    if (buffer.size() < headerAndMeta || static_cast<std::uint64_t>(buffer.size() - headerAndMeta) != payloadLength) {
        return std::nullopt;
    }

    return EnvelopeView(data, timestampNs, payloadLength, metadataLength, protocol, version);
}

std::optional<EnvelopeView> EnvelopeView::from(Common::Compat::span<const std::byte> buffer) noexcept
{
    return parse(buffer, true);
}

std::optional<EnvelopeView> EnvelopeView::fromUnbounded(Common::Compat::span<const std::byte> buffer) noexcept
{
    return parse(buffer, false);
}

Common::Compat::span<const std::byte> EnvelopeView::frame() const noexcept
{
    return Common::Compat::span<const std::byte>(
        m_frameData,
        sizeof(EnvelopeHeader) + m_metadataLength + m_payloadLength);
}

Common::Compat::span<const std::byte> EnvelopeView::metadata() const noexcept
{
    return Common::Compat::span<const std::byte>(
        m_frameData + sizeof(EnvelopeHeader),
        m_metadataLength);
}

Common::Compat::span<const std::byte> EnvelopeView::payload() const noexcept
{
    return Common::Compat::span<const std::byte>(
        m_frameData + sizeof(EnvelopeHeader) + m_metadataLength,
        m_payloadLength);
}

ProtocolId EnvelopeView::protocol() const noexcept
{
    return m_protocol;
}

std::uint64_t EnvelopeView::timestampNs() const noexcept
{
    return m_timestampNs;
}

std::uint8_t EnvelopeView::version() const noexcept
{
    return m_version;
}

} // namespace Backend
