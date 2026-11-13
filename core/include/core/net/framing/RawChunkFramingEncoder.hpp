#pragma once

#include "core/net/framing/IFramingEncoder.hpp"
#include <vector>

namespace Core::Net::Framing {

/**
 * @brief Raw chunk encoder for transparent L4 stream proxying (identity passthrough).
 */
class RawChunkFramingEncoder : public IFramingEncoder {
public:
    RawChunkFramingEncoder() = default;
    ~RawChunkFramingEncoder() override = default;

    [[nodiscard]] std::vector<std::byte> encode(Common::Compat::span<const std::byte> payload) const override
    {
        return std::vector<std::byte>(payload.begin(), payload.end());
    }
};

} // namespace Core::Net::Framing
