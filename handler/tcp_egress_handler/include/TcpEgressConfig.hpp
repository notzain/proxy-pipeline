#pragma once

#include "core/config/ConfigItem.hpp"
#include "core/config/ConfigSection.hpp"
#include "core/net/framing/LengthFramingParser.hpp"
#include "core/serialization/TypeTraits.hpp"
#include <array>
#include <cstdint>
#include <string>

namespace Proxy::Handler {

/**
 * @brief Stream framing mode for TcpEgressHandler.
 */
enum class TcpEgressFramingMode {
    Preserve,
    LengthPrefixed,
    Delimiter,
    Raw,
    Envelope
};

/**
 * @brief Strongly-typed configuration section for TcpEgressHandler.
 */
struct TcpEgressConfig : public Core::Config::ConfigSection {
    Core::Config::ConfigItem<std::string> destHost { this, "egress.dest_host", "127.0.0.1" };
    Core::Config::ConfigItem<int> destPort { this, "egress.dest_port", 9200 };
    Core::Config::ConfigItem<TcpEgressFramingMode> framing { this, "egress.framing", TcpEgressFramingMode::Preserve };
    Core::Config::ConfigItem<std::string> delimiter { this, "egress.delimiter", "\n" };
    Core::Config::ConfigItem<int> lengthBytes { this, "egress.length_bytes", 4 };
    Core::Config::ConfigItem<Core::Net::Framing::Endianness> lengthEndian { this, "egress.length_endian", Core::Net::Framing::Endianness::Big };
    Core::Config::ConfigItem<bool> lengthIncludesPrefix { this, "egress.length_includes_prefix", false };
    Core::Config::ConfigItem<int> bufferSize { this, "egress.buffer_size", 8 * 1024 * 1024 };
};

} // namespace Proxy::Handler

namespace Core::Serialization {

template <>
struct EnumTraits<Proxy::Handler::TcpEgressFramingMode> {
    static constexpr auto entries()
    {
        return std::array {
            Core::Serialization::enumEntry("preserve", Proxy::Handler::TcpEgressFramingMode::Preserve),
            Core::Serialization::enumEntry("length_prefixed", Proxy::Handler::TcpEgressFramingMode::LengthPrefixed),
            Core::Serialization::enumEntry("delimiter", Proxy::Handler::TcpEgressFramingMode::Delimiter),
            Core::Serialization::enumEntry("raw", Proxy::Handler::TcpEgressFramingMode::Raw),
            Core::Serialization::enumEntry("envelope", Proxy::Handler::TcpEgressFramingMode::Envelope)
        };
    }
};

} // namespace Core::Serialization
