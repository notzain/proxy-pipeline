#pragma once

#include "core/serialization/TypeTraits.hpp"
#include <array>
#include <cstdint>
#include <string>
#include <tuple>

namespace Proxy::Handler {

/**
 * @brief Transmission mode for UdpEgressHandler.
 */
enum class UdpEgressMode {
    ReplyToOrigin,
    Forward
};

/**
 * @brief Strongly-typed configuration for UdpEgressHandler.
 */
struct UdpEgressConfig {
    UdpEgressMode mode { UdpEgressMode::ReplyToOrigin };
    std::string destHost { "127.0.0.1" };
    int destPort { 9200 };
};

} // namespace Proxy::Handler

namespace Core::Serialization {

template <>
struct EnumTraits<Proxy::Handler::UdpEgressMode> {
    static constexpr auto entries()
    {
        return std::array {
            Core::Serialization::enumEntry("reply_to_origin", Proxy::Handler::UdpEgressMode::ReplyToOrigin),
            Core::Serialization::enumEntry("forward", Proxy::Handler::UdpEgressMode::Forward)
        };
    }
};

template <>
struct TypeTraits<Proxy::Handler::UdpEgressConfig> {
    static constexpr auto fields()
    {
        return std::make_tuple(
            Core::Serialization::field("mode", &Proxy::Handler::UdpEgressConfig::mode),
            Core::Serialization::field("dest_host", &Proxy::Handler::UdpEgressConfig::destHost),
            Core::Serialization::field("dest_port", &Proxy::Handler::UdpEgressConfig::destPort));
    }
};

} // namespace Core::Serialization
