#pragma once

#include <string_view>

namespace Core::Handler {

/**
 * @brief High-level operational role of a handler in the pipeline topology.
 */
enum class HandlerRole {
    Processor, ///< Standard intermediate processing node (receives via input channel, sends to output channel)
    Generator, ///< Autonomous synthetic message generator driven by internal timers or step() ticks
    ExternalIngress, ///< Gateway receiving messages from external network protocols (UDP, HTTP, etc.)
    ExternalEgress ///< Gateway sending pipeline messages outwards to external network protocols
};

/**
 * @brief Open, extensible network/transport protocol utilized by ingress or egress handlers.
 *
 * Designed as an open identifier wrapping std::string_view so new or custom protocol handlers
 * (e.g. "tcp", "udp", "ws", "kafka", "grpc") can be created anywhere without modifying
 * Core::Handler headers.
 */
class HandlerProtocol {
public:
    constexpr HandlerProtocol() noexcept = default;
    constexpr explicit HandlerProtocol(std::string_view name) noexcept
        : m_name(name)
    {
    }

    [[nodiscard]] constexpr std::string_view name() const noexcept { return m_name; }
    [[nodiscard]] constexpr bool empty() const noexcept { return m_name.empty() || m_name == "none"; }

    constexpr bool operator==(const HandlerProtocol& other) const noexcept = default;
    constexpr bool operator==(std::string_view other) const noexcept { return m_name == other; }

    // Backward-compatible named static accessor methods
    [[nodiscard]] static constexpr HandlerProtocol None() noexcept { return HandlerProtocol("none"); }
    [[nodiscard]] static constexpr HandlerProtocol Udp() noexcept { return HandlerProtocol("udp"); }
    [[nodiscard]] static constexpr HandlerProtocol Tcp() noexcept { return HandlerProtocol("tcp"); }
    [[nodiscard]] static constexpr HandlerProtocol Http() noexcept { return HandlerProtocol("http"); }

private:
    std::string_view m_name { "none" };
};

namespace Protocols {
    inline constexpr HandlerProtocol None { "none" };
    inline constexpr HandlerProtocol Udp { "udp" };
    inline constexpr HandlerProtocol Tcp { "tcp" };
    inline constexpr HandlerProtocol Http { "http" };
} // namespace Protocols

/**
 * @brief Converts a HandlerRole to its canonical string representation.
 */
[[nodiscard]] constexpr std::string_view toString(HandlerRole role) noexcept
{
    switch (role) {
    case HandlerRole::Processor:
        return "processor";
    case HandlerRole::Generator:
        return "generator";
    case HandlerRole::ExternalIngress:
        return "external_ingress";
    case HandlerRole::ExternalEgress:
        return "external_egress";
    }
    return "processor";
}

/**
 * @brief Converts a HandlerProtocol to its canonical string representation.
 */
[[nodiscard]] constexpr std::string_view toString(HandlerProtocol protocol) noexcept
{
    return protocol.name();
}

} // namespace Core::Handler
