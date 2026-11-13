#include "core/net/framing/LengthFramingEncoder.hpp"
#include <cstdint>

namespace Core::Net::Framing {

LengthFramingEncoder::LengthFramingEncoder(LengthFramingConfig config)
    : m_config(config)
{
    if (m_config.lengthBytes != 1 && m_config.lengthBytes != 2 && m_config.lengthBytes != 4 && m_config.lengthBytes != 8) {
        m_config.lengthBytes = 4;
    }
}

std::vector<std::byte> LengthFramingEncoder::encode(Common::Compat::span<const std::byte> payload) const
{
    std::uint64_t len = payload.size();
    if (m_config.lengthIncludesPrefix) {
        len += m_config.lengthBytes;
    }

    std::vector<std::byte> wire;
    wire.reserve(m_config.lengthBytes + payload.size());

    if (m_config.endianness == Endianness::Big) {
        for (std::size_t i = m_config.lengthBytes; i > 0; --i) {
            auto shift = (i - 1) * 8;
            wire.push_back(static_cast<std::byte>((len >> shift) & 0xFF));
        }
    } else {
        for (std::size_t i = 0; i < m_config.lengthBytes; ++i) {
            wire.push_back(static_cast<std::byte>((len >> (i * 8)) & 0xFF));
        }
    }

    wire.insert(wire.end(), payload.begin(), payload.end());
    return wire;
}

} // namespace Core::Net::Framing
