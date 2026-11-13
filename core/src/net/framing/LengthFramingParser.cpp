#include "core/net/framing/LengthFramingParser.hpp"
#include <algorithm>
#include <cstring>

namespace Core::Net::Framing {

LengthFramingParser::LengthFramingParser(LengthFramingConfig config)
    : m_config(config)
{
    if (m_config.lengthBytes != 1 && m_config.lengthBytes != 2 && m_config.lengthBytes != 4 && m_config.lengthBytes != 8) {
        m_config.lengthBytes = 4;
    }
}

void LengthFramingParser::pushChunk(Common::Compat::span<const std::byte> chunk)
{
    if (chunk.empty()) {
        return;
    }
    m_buffer.insert(m_buffer.end(), chunk.begin(), chunk.end());
}

std::optional<std::size_t> LengthFramingParser::decodeLength() const noexcept
{
    if (m_buffer.size() < m_config.lengthBytes) {
        return std::nullopt;
    }

    std::uint64_t val = 0;
    if (m_config.endianness == Endianness::Big) {
        for (std::size_t i = 0; i < m_config.lengthBytes; ++i) {
            val = (val << 8) | static_cast<std::uint8_t>(m_buffer[i]);
        }
    } else {
        for (std::size_t i = 0; i < m_config.lengthBytes; ++i) {
            val |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(m_buffer[i])) << (i * 8);
        }
    }

    if (m_config.lengthIncludesPrefix) {
        if (val < m_config.lengthBytes) {
            return std::nullopt;
        }
        val -= m_config.lengthBytes;
    }

    return static_cast<std::size_t>(val);
}

std::optional<Frame> LengthFramingParser::nextFrame()
{
    auto maybeLen = decodeLength();
    if (!maybeLen) {
        return std::nullopt;
    }

    const std::size_t payloadLen = *maybeLen;
    if (payloadLen > m_config.maxFrameSize) {
        // Guard against runaway/malformed frame requests
        m_buffer.clear();
        return std::nullopt;
    }

    const std::size_t totalWireSize = m_config.lengthBytes + payloadLen;
    if (m_buffer.size() < totalWireSize) {
        return std::nullopt;
    }

    Frame frame;
    frame.payload.assign(
        m_buffer.begin() + m_config.lengthBytes,
        m_buffer.begin() + totalWireSize);

    frame.rawWireFrame.assign(
        m_buffer.begin(),
        m_buffer.begin() + totalWireSize);

    m_buffer.erase(m_buffer.begin(), m_buffer.begin() + totalWireSize);
    return frame;
}

void LengthFramingParser::reset()
{
    m_buffer.clear();
}

std::size_t LengthFramingParser::bufferedBytes() const noexcept
{
    return m_buffer.size();
}

} // namespace Core::Net::Framing
