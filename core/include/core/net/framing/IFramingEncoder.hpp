#pragma once

#include "common/compat/Span.hpp"
#include <cstddef>
#include <vector>

namespace Core::Net::Framing {

/**
 * @brief Abstract interface for encoding application payloads or raw frames into wire-ready TCP byte sequences.
 */
class IFramingEncoder {
public:
    virtual ~IFramingEncoder() = default;

    /**
     * @brief Encodes an application payload into a framed wire buffer.
     * @param payload Non-owning view of the application payload bytes.
     * @return Encoded wire bytes ready to be written to a TCP socket.
     */
    [[nodiscard]] virtual std::vector<std::byte> encode(Common::Compat::span<const std::byte> payload) const = 0;
};

} // namespace Core::Net::Framing
