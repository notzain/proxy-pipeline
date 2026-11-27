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
 * @brief Stream framing mode for TcpIngressHandler.
 */
enum class TcpIngressFramingMode {
    Auto,
    LengthPrefixed,
    Delimiter,
    Raw,
    Envelope
};

/**
 * @brief Strongly-typed configuration section for TcpIngressHandler.
 */
struct TcpIngressConfig : public Core::Config::ConfigSection {
    Core::Config::ConfigItem<std::string> host { this, "ingress.host", "0.0.0.0" };
    Core::Config::ConfigItem<int> port { this, "ingress.port", 9000 };
    Core::Config::ConfigItem<int> bufferSize { this, "ingress.buffer_size", 8 * 1024 * 1024 };
    Core::Config::ConfigItem<TcpIngressFramingMode> framing { this, "ingress.framing", TcpIngressFramingMode::Auto };
    Core::Config::ConfigItem<int> lengthBytes { this, "ingress.length_bytes", 4 };
    Core::Config::ConfigItem<Core::Net::Framing::Endianness> lengthEndian { this, "ingress.length_endian", Core::Net::Framing::Endianness::Big };
    Core::Config::ConfigItem<bool> lengthIncludesPrefix { this, "ingress.length_includes_prefix", false };
    Core::Config::ConfigItem<std::string> delimiter { this, "ingress.delimiter", "\n" };
    Core::Config::ConfigItem<bool> stripDelimiter { this, "ingress.strip_delimiter", true };
    Core::Config::ConfigItem<int> maxFrameSize { this, "ingress.max_frame_size", 16 * 1024 * 1024 };
};

} // namespace Proxy::Handler

namespace Core::Serialization {

template <>
struct EnumTraits<Proxy::Handler::TcpIngressFramingMode> {
    static constexpr auto entries()
    {
        return std::array {
            Core::Serialization::enumEntry("auto", Proxy::Handler::TcpIngressFramingMode::Auto),
            Core::Serialization::enumEntry("length_prefixed", Proxy::Handler::TcpIngressFramingMode::LengthPrefixed),
            Core::Serialization::enumEntry("delimiter", Proxy::Handler::TcpIngressFramingMode::Delimiter),
            Core::Serialization::enumEntry("raw", Proxy::Handler::TcpIngressFramingMode::Raw),
            Core::Serialization::enumEntry("envelope", Proxy::Handler::TcpIngressFramingMode::Envelope)
        };
    }
};

} // namespace Core::Serialization
