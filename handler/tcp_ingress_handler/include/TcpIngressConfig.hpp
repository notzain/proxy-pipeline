#pragma once

#include "core/net/framing/LengthFramingParser.hpp"
#include "core/serialization/TypeTraits.hpp"
#include <array>
#include <cstdint>
#include <string>
#include <tuple>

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
 * @brief Strongly-typed configuration for TcpIngressHandler.
 */
struct TcpIngressConfig {
    std::string host { "0.0.0.0" };
    int port { 9000 };
    int bufferSize { 8 * 1024 * 1024 };
    TcpIngressFramingMode framing { TcpIngressFramingMode::Auto };
    int lengthBytes { 4 };
    Core::Net::Framing::Endianness lengthEndian { Core::Net::Framing::Endianness::Big };
    bool lengthIncludesPrefix { false };
    std::string delimiter { "\n" };
    bool stripDelimiter { true };
    int maxFrameSize { 16 * 1024 * 1024 };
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

template <>
struct TypeTraits<Proxy::Handler::TcpIngressConfig> {
    static constexpr auto fields()
    {
        return std::make_tuple(
            Core::Serialization::field("host", &Proxy::Handler::TcpIngressConfig::host),
            Core::Serialization::field("port", &Proxy::Handler::TcpIngressConfig::port),
            Core::Serialization::field("buffer_size", &Proxy::Handler::TcpIngressConfig::bufferSize),
            Core::Serialization::field("framing", &Proxy::Handler::TcpIngressConfig::framing),
            Core::Serialization::field("length_bytes", &Proxy::Handler::TcpIngressConfig::lengthBytes),
            Core::Serialization::field("length_endian", &Proxy::Handler::TcpIngressConfig::lengthEndian),
            Core::Serialization::field("length_includes_prefix", &Proxy::Handler::TcpIngressConfig::lengthIncludesPrefix),
            Core::Serialization::field("delimiter", &Proxy::Handler::TcpIngressConfig::delimiter),
            Core::Serialization::field("strip_delimiter", &Proxy::Handler::TcpIngressConfig::stripDelimiter),
            Core::Serialization::field("max_frame_size", &Proxy::Handler::TcpIngressConfig::maxFrameSize));
    }
};

} // namespace Core::Serialization
