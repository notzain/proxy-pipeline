#pragma once

#include "core/net/framing/IFramingParser.hpp"
#include <cstddef>
#include <string>
#include <vector>

namespace Core::Net::Framing {

/**
 * @brief Configuration settings for delimiter-based stream framing.
 */
struct DelimiterFramingConfig {
    std::string delimiter { "\n" }; ///< Delimiter byte sequence (e.g. "\n" or "\r\n").
    bool stripDelimiter { true }; ///< True if delimiter should be stripped from payload (remains in rawWireFrame).
    std::size_t maxFrameSize { 16 * 1024 * 1024 }; ///< Maximum allowed frame size to prevent unbounded memory growth.
};

/**
 * @brief Parser that extracts messages separated by a specific byte sequence delimiter.
 */
class DelimiterFramingParser : public IFramingParser {
public:
    explicit DelimiterFramingParser(DelimiterFramingConfig config = { });
    ~DelimiterFramingParser() override = default;

    void pushChunk(Common::Compat::span<const std::byte> chunk) override;
    [[nodiscard]] std::optional<Frame> nextFrame() override;
    void reset() override;
    [[nodiscard]] std::size_t bufferedBytes() const noexcept override;

private:
    DelimiterFramingConfig m_config;
    std::vector<std::byte> m_buffer;
};

} // namespace Core::Net::Framing
