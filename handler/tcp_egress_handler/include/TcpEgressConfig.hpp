#pragma once

#include "core/net/framing/LengthFramingParser.hpp"
#include "core/serialization/TypeTraits.hpp"
#include <array>
#include <cstdint>
#include <string>
#include <tuple>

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
 * @brief Strongly-typed configuration for TcpEgressHandler.
 */
struct TcpEgressConfig {
    std::string destHost { "127.0.0.1" };
    int destPort { 9200 };
    TcpEgressFramingMode framing { TcpEgressFramingMode::Preserve };
    std::string delimiter { "\n" };
    int lengthBytes { 4 };
    Core::Net::Framing::Endianness lengthEndian { Core::Net::Framing::Endianness::Big };
    bool lengthIncludesPrefix { false };
    int bufferSize { 8 * 1024 * 1024 };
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

template <>
struct TypeTraits<Proxy::Handler::TcpEgressConfig> {
    static constexpr auto fields()
    {
        return std::make_tuple(
            Core::Serialization::field("dest_host", &Proxy::Handler::TcpEgressConfig::destHost),
            Core::Serialization::field("dest_port", &Proxy::Handler::TcpEgressConfig::destPort),
            Core::Serialization::field("framing", &Proxy::Handler::TcpEgressConfig::framing),
            Core::Serialization::field("delimiter", &Proxy::Handler::TcpEgressConfig::delimiter),
            Core::Serialization::field("length_bytes", &Proxy::Handler::TcpEgressConfig::lengthBytes),
            Core::Serialization::field("length_endian", &Proxy::Handler::TcpEgressConfig::lengthEndian),
            Core::Serialization::field("length_includes_prefix", &Proxy::Handler::TcpEgressConfig::lengthIncludesPrefix),
            Core::Serialization::field("buffer_size", &Proxy::Handler::TcpEgressConfig::bufferSize));
    }
};

} // namespace Core::Serialization
