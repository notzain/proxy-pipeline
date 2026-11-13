#pragma once

#include "core/net/framing/DelimiterFramingParser.hpp"
#include "core/net/framing/IFramingEncoder.hpp"
#include <string>
#include <vector>

namespace Core::Net::Framing {

/**
 * @brief Encodes application payloads into delimiter-terminated wire byte sequences.
 */
class DelimiterFramingEncoder : public IFramingEncoder {
public:
    explicit DelimiterFramingEncoder(DelimiterFramingConfig config = { });
    ~DelimiterFramingEncoder() override = default;

    [[nodiscard]] std::vector<std::byte> encode(Common::Compat::span<const std::byte> payload) const override;

private:
    DelimiterFramingConfig m_config;
};

} // namespace Core::Net::Framing
