#include "core/net/framing/RawChunkFramingParser.hpp"

namespace Core::Net::Framing {

void RawChunkFramingParser::pushChunk(Common::Compat::span<const std::byte> chunk)
{
    if (chunk.empty()) {
        return;
    }
    m_buffer.insert(m_buffer.end(), chunk.begin(), chunk.end());
}

std::optional<Frame> RawChunkFramingParser::nextFrame()
{
    if (m_buffer.empty()) {
        return std::nullopt;
    }

    Frame frame;
    frame.payload = std::move(m_buffer);
    frame.rawWireFrame = frame.payload; // Identical
    m_buffer.clear();
    return frame;
}

void RawChunkFramingParser::reset()
{
    m_buffer.clear();
}

std::size_t RawChunkFramingParser::bufferedBytes() const noexcept
{
    return m_buffer.size();
}

} // namespace Core::Net::Framing
