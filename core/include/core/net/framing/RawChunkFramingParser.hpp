#pragma once

#include "core/net/framing/IFramingParser.hpp"
#include <vector>

namespace Core::Net::Framing {

/**
 * @brief Raw chunk framing parser for transparent L4 stream proxying.
 *
 * Forwards chunks immediately as discrete frames without boundary inspection.
 */
class RawChunkFramingParser : public IFramingParser {
public:
    RawChunkFramingParser() = default;
    ~RawChunkFramingParser() override = default;

    void pushChunk(Common::Compat::span<const std::byte> chunk) override;
    [[nodiscard]] std::optional<Frame> nextFrame() override;
    void reset() override;
    [[nodiscard]] std::size_t bufferedBytes() const noexcept override;

private:
    std::vector<std::byte> m_buffer;
};

} // namespace Core::Net::Framing
