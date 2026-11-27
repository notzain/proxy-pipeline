#include "core/net/framing/EnvelopeFramingParser.hpp"
#include "common/io/WireFormat.hpp"

namespace Core::Net::Framing {

void EnvelopeFramingParser::pushChunk(Common::Compat::span<const std::byte> chunk)
{
    if (chunk.empty()) {
        return;
    }
    m_buffer.insert(m_buffer.end(), chunk.begin(), chunk.end());
}

std::optional<Frame> EnvelopeFramingParser::nextFrame()
{
    constexpr std::size_t headerSize = sizeof(Backend::EnvelopeHeader);
    if (m_buffer.size() < headerSize) {
        return std::nullopt;
    }

    const std::byte* data = m_buffer.data();
    std::uint16_t magic = Common::IO::Wire::readUint16Be(data);

    // Verify magic bytes
    if (magic != Backend::EnvelopeMagic) {
        // Discard invalid first byte to search for magic resync
        m_buffer.erase(m_buffer.begin());
        return std::nullopt;
    }

    std::uint16_t metadataLength = Common::IO::Wire::readUint16Be(data + 4);
    std::uint64_t payloadLength = Common::IO::Wire::readUint64Be(data + 6);

    if (payloadLength > m_buffer.size() - headerSize - metadataLength) {
        return std::nullopt;
    }

    const std::size_t totalFrameSize = headerSize + metadataLength + static_cast<std::size_t>(payloadLength);
    if (m_buffer.size() < totalFrameSize) {
        return std::nullopt;
    }

    Frame frame;
    frame.rawWireFrame.assign(m_buffer.begin(), m_buffer.begin() + totalFrameSize);

    // Payload is the application portion following header and metadata
    const auto payloadStart = m_buffer.begin() + headerSize + metadataLength;
    frame.payload.assign(payloadStart, payloadStart + payloadLength);

    m_buffer.erase(m_buffer.begin(), m_buffer.begin() + totalFrameSize);
    return frame;
}

void EnvelopeFramingParser::reset()
{
    m_buffer.clear();
}

std::size_t EnvelopeFramingParser::bufferedBytes() const noexcept
{
    return m_buffer.size();
}

} // namespace Core::Net::Framing
