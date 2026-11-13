#include "core/net/framing/DelimiterFramingEncoder.hpp"

namespace Core::Net::Framing {

DelimiterFramingEncoder::DelimiterFramingEncoder(DelimiterFramingConfig config)
    : m_config(std::move(config))
{
    if (m_config.delimiter.empty()) {
        m_config.delimiter = "\n";
    }
}

std::vector<std::byte> DelimiterFramingEncoder::encode(Common::Compat::span<const std::byte> payload) const
{
    std::vector<std::byte> wire;
    wire.reserve(payload.size() + m_config.delimiter.size());
    wire.insert(wire.end(), payload.begin(), payload.end());

    const auto* delimBytes = reinterpret_cast<const std::byte*>(m_config.delimiter.data());
    wire.insert(wire.end(), delimBytes, delimBytes + m_config.delimiter.size());
    return wire;
}

} // namespace Core::Net::Framing
