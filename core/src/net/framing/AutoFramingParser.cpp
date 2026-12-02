#include "core/net/framing/AutoFramingParser.hpp"
#include "core/net/framing/DelimiterFramingParser.hpp"
#include "core/net/framing/EnvelopeFramingParser.hpp"
#include "core/net/framing/LengthFramingParser.hpp"
#include "core/net/framing/RawChunkFramingParser.hpp"
#include <algorithm>
#include <cctype>

namespace Core::Net::Framing {

AutoFramingParser::AutoFramingParser(std::size_t maxSniffBytes)
    : m_maxSniffBytes(maxSniffBytes)
{
}

void AutoFramingParser::pushChunk(Common::Compat::span<const std::byte> chunk)
{
    if (chunk.empty()) {
        return;
    }

    if (m_activeParser) {
        m_activeParser->pushChunk(chunk);
        return;
    }

    m_sniffBuffer.insert(m_sniffBuffer.end(), chunk.begin(), chunk.end());
    sniff();
}

void AutoFramingParser::sniff()
{
    if (m_sniffBuffer.empty() || m_activeParser) {
        return;
    }

    // 1. Check for native Proxy Envelope Header magic: 0x5058 ('PX')
    if (m_sniffBuffer.size() >= 2) {
        auto b0 = static_cast<std::uint8_t>(m_sniffBuffer[0]);
        auto b1 = static_cast<std::uint8_t>(m_sniffBuffer[1]);
        std::uint16_t magic = static_cast<std::uint16_t>((b1 << 8) | b0);
        if (magic == Backend::EnvelopeMagic || (b0 == 'P' && b1 == 'X')) {
            m_detectedMode = DetectedFramingMode::Envelope;
            m_activeParser = std::make_unique<EnvelopeFramingParser>();
            m_activeParser->pushChunk(m_sniffBuffer);
            m_sniffBuffer.clear();
            return;
        }
    }

    // 2. Check for text/delimiter-based streams (e.g. JSON, XML, line-based text)
    // First byte is printable ASCII or newline
    char firstChar = static_cast<char>(m_sniffBuffer[0]);
    if (std::isprint(static_cast<unsigned char>(firstChar)) || firstChar == '\n' || firstChar == '\r') {
        // Look for newline delimiter
        for (std::size_t i = 0; i < m_sniffBuffer.size(); ++i) {
            char c = static_cast<char>(m_sniffBuffer[i]);
            if (c == '\n') {
                // Determine whether it is CRLF or LF
                std::string delim = "\n";
                if (i > 0 && static_cast<char>(m_sniffBuffer[i - 1]) == '\r') {
                    delim = "\r\n";
                }
                m_detectedMode = DetectedFramingMode::Delimiter;
                m_activeParser = std::make_unique<DelimiterFramingParser>(DelimiterFramingConfig { .delimiter = std::move(delim) });
                m_activeParser->pushChunk(m_sniffBuffer);
                m_sniffBuffer.clear();
                return;
            }
        }
    }

    // 3. Check for binary 4-byte big-endian length prefix
    if (m_sniffBuffer.size() >= 4) {
        std::uint32_t len = (static_cast<std::uint32_t>(static_cast<std::uint8_t>(m_sniffBuffer[0])) << 24)
            | (static_cast<std::uint32_t>(static_cast<std::uint8_t>(m_sniffBuffer[1])) << 16)
            | (static_cast<std::uint32_t>(static_cast<std::uint8_t>(m_sniffBuffer[2])) << 8)
            | static_cast<std::uint32_t>(static_cast<std::uint8_t>(m_sniffBuffer[3]));

        // Sanity check: valid frame length between 1 byte and 16MB
        if (len > 0 && len <= (16 * 1024 * 1024)) {
            m_detectedMode = DetectedFramingMode::LengthPrefixed;
            m_activeParser = std::make_unique<LengthFramingParser>(LengthFramingConfig {
                .lengthBytes = 4,
                .endianness = Endianness::Big,
                .lengthIncludesPrefix = false });
            m_activeParser->pushChunk(m_sniffBuffer);
            m_sniffBuffer.clear();
            return;
        }
    }

    // 4. If buffer exceeds max sniffing limit, fallback to RawChunkFraming
    if (m_sniffBuffer.size() >= m_maxSniffBytes) {
        m_detectedMode = DetectedFramingMode::Raw;
        m_activeParser = std::make_unique<RawChunkFramingParser>();
        m_activeParser->pushChunk(m_sniffBuffer);
        m_sniffBuffer.clear();
    }
}

std::optional<Frame> AutoFramingParser::nextFrame()
{
    if (!m_activeParser) {
        sniff();
    }
    if (m_activeParser) {
        return m_activeParser->nextFrame();
    }
    return std::nullopt;
}

void AutoFramingParser::reset()
{
    m_detectedMode = DetectedFramingMode::Unknown;
    m_activeParser.reset();
    m_sniffBuffer.clear();
}

std::size_t AutoFramingParser::bufferedBytes() const noexcept
{
    if (m_activeParser) {
        return m_activeParser->bufferedBytes();
    }
    return m_sniffBuffer.size();
}

} // namespace Core::Net::Framing
