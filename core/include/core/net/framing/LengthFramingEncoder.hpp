#pragma once

#include "core/net/framing/IFramingEncoder.hpp"
#include "core/net/framing/LengthFramingParser.hpp"
#include <cstddef>
#include <vector>

namespace Core::Net::Framing {

/**
 * @brief Encodes application payloads into length-prefixed wire byte frames.
 */
class LengthFramingEncoder : public IFramingEncoder {
public:
    explicit LengthFramingEncoder(LengthFramingConfig config = { });
    ~LengthFramingEncoder() override = default;

    [[nodiscard]] std::vector<std::byte> encode(Common::Compat::span<const std::byte> payload) const override;

private:
    LengthFramingConfig m_config;
};

} // namespace Core::Net::Framing
