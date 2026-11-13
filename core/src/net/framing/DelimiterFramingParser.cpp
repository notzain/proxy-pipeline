#include "core/net/framing/DelimiterFramingParser.hpp"
#include <algorithm>

namespace Core::Net::Framing {

DelimiterFramingParser::DelimiterFramingParser(DelimiterFramingConfig config)
    : m_config(std::move(config))
{
    if (m_config.delimiter.empty()) {
        m_config.delimiter = "\n";
    }
}

void DelimiterFramingParser::pushChunk(Common::Compat::span<const std::byte> chunk)
{
    if (chunk.empty()) {
        return;
    }
    m_buffer.insert(m_buffer.end(), chunk.begin(), chunk.end());
}

std::optional<Frame> DelimiterFramingParser::nextFrame()
{
    if (m_buffer.empty()) {
        return std::nullopt;
    }

    const auto delimSize = m_config.delimiter.size();
    const auto* delimBytes = reinterpret_cast<const std::byte*>(m_config.delimiter.data());

    auto it = std::search(m_buffer.begin(), m_buffer.end(), delimBytes, delimBytes + delimSize);
    if (it == m_buffer.end()) {
        if (m_buffer.size() > m_config.maxFrameSize) {
            // Drop buffer if it exceeds max size without seeing delimiter
            m_buffer.clear();
        }
        return std::nullopt;
    }

    const auto frameEndOffset = std::distance(m_buffer.begin(), it);
    const auto totalWireSize = frameEndOffset + delimSize;

    Frame frame;
    frame.rawWireFrame.assign(m_buffer.begin(), m_buffer.begin() + totalWireSize);

    if (m_config.stripDelimiter) {
        frame.payload.assign(m_buffer.begin(), m_buffer.begin() + frameEndOffset);
    } else {
        frame.payload.assign(m_buffer.begin(), m_buffer.begin() + totalWireSize);
    }

    m_buffer.erase(m_buffer.begin(), m_buffer.begin() + totalWireSize);
    return frame;
}

void DelimiterFramingParser::reset()
{
    m_buffer.clear();
}

std::size_t DelimiterFramingParser::bufferedBytes() const noexcept
{
    return m_buffer.size();
}

} // namespace Core::Net::Framing
