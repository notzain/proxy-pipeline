#pragma once

#include "backend/message/EnvelopeHeader.hpp"
#include "core/net/framing/IFramingEncoder.hpp"
#include <vector>

namespace Core::Net::Framing {

/**
 * @brief Encodes application payloads into native Backend::EnvelopeHeader wire byte sequences.
 */
class EnvelopeFramingEncoder : public IFramingEncoder {
public:
    EnvelopeFramingEncoder() = default;
    ~EnvelopeFramingEncoder() override = default;

    [[nodiscard]] std::vector<std::byte> encode(Common::Compat::span<const std::byte> payload) const override;
};

} // namespace Core::Net::Framing
