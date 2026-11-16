#pragma once

#include "core/config/ConfigItem.hpp"
#include "core/config/ConfigSection.hpp"
#include "core/serialization/TypeTraits.hpp"
#include <array>
#include <cstdint>
#include <string>

namespace Proxy::Handler {

/**
 * @brief Transmission mode for UdpEgressHandler.
 */
enum class UdpEgressMode {
    ReplyToOrigin,
    Forward
};

/**
 * @brief Strongly-typed configuration section for UdpEgressHandler.
 */
struct UdpEgressConfig : public Core::Config::ConfigSection {
    Core::Config::ConfigItem<UdpEgressMode> mode { this, "egress.mode", UdpEgressMode::ReplyToOrigin };
    Core::Config::ConfigItem<std::string> destHost { this, "egress.dest_host", "127.0.0.1" };
    Core::Config::ConfigItem<int> destPort { this, "egress.dest_port", 9200 };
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

} // namespace Core::Serialization
