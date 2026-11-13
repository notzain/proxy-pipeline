#pragma once

#include "backend/message/EnvelopeHeader.hpp"
#include "core/net/framing/IFramingParser.hpp"
#include <vector>

namespace Core::Net::Framing {

/**
 * @brief Parser that frames messages conforming to the native Backend::EnvelopeHeader wire protocol.
 */
class EnvelopeFramingParser : public IFramingParser {
public:
    EnvelopeFramingParser() = default;
    ~EnvelopeFramingParser() override = default;

    void pushChunk(Common::Compat::span<const std::byte> chunk) override;
    [[nodiscard]] std::optional<Frame> nextFrame() override;
    void reset() override;
    [[nodiscard]] std::size_t bufferedBytes() const noexcept override;

private:
    std::vector<std::byte> m_buffer;
};

} // namespace Core::Net::Framing
