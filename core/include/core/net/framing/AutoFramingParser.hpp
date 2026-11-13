#pragma once

#include "core/net/framing/DelimiterFramingParser.hpp"
#include "core/net/framing/EnvelopeFramingParser.hpp"
#include "core/net/framing/IFramingParser.hpp"
#include "core/net/framing/LengthFramingParser.hpp"
#include "core/net/framing/RawChunkFramingParser.hpp"
#include <memory>
#include <vector>

namespace Core::Net::Framing {

enum class DetectedFramingMode {
    Unknown,
    Envelope,
    Delimiter,
    LengthPrefixed,
    Raw
};

/**
 * @brief Adaptive protocol sniffer that automatically detects framing format on stream ingress
 * and transitions to the optimal dedicated framing parser.
 */
class AutoFramingParser : public IFramingParser {
public:
    explicit AutoFramingParser(std::size_t maxSniffBytes = 1024);
    ~AutoFramingParser() override = default;

    void pushChunk(Common::Compat::span<const std::byte> chunk) override;
    [[nodiscard]] std::optional<Frame> nextFrame() override;
    void reset() override;
    [[nodiscard]] std::size_t bufferedBytes() const noexcept override;

    [[nodiscard]] DetectedFramingMode detectedMode() const noexcept { return m_detectedMode; }

private:
    void sniff();

    std::size_t m_maxSniffBytes;
    DetectedFramingMode m_detectedMode { DetectedFramingMode::Unknown };
    std::unique_ptr<IFramingParser> m_activeParser;
    std::vector<std::byte> m_sniffBuffer;
};

} // namespace Core::Net::Framing
