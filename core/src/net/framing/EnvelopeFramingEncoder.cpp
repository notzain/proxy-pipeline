#include "core/net/framing/EnvelopeFramingEncoder.hpp"
#include <cstring>

namespace Core::Net::Framing {

std::vector<std::byte> EnvelopeFramingEncoder::encode(Common::Compat::span<const std::byte> payload) const
{
    constexpr std::size_t headerSize = sizeof(Backend::EnvelopeHeader);
    std::vector<std::byte> wire(headerSize + payload.size());

    Backend::writeEnvelopeHeader(
        Common::Compat::span<std::byte>(wire.data(), headerSize),
        Backend::RawProtocol,
        0,
        static_cast<std::uint32_t>(payload.size()));

    if (!payload.empty()) {
        std::memcpy(wire.data() + headerSize, payload.data(), payload.size());
    }

    return wire;
}

} // namespace Core::Net::Framing
