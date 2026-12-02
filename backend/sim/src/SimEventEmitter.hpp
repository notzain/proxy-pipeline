#pragma once

#include "common/compat/Span.hpp"
#include <cstddef>
#include <string>
#include <string_view>

namespace Proxy::Backend::Sim {

/**
 * @brief Emits JSON-encoded simulation hop and egress telemetry events over UDP.
 *
 * Uses `nlohmann::json` for safe RFC-8259 serialization, replacing duplicated manual
 * string-escaping logic across `SimInputChannel` and `SimOutputChannel`.
 */
class SimEventEmitter {
public:
    SimEventEmitter(std::string eventHost, int eventPort);
    ~SimEventEmitter();

    SimEventEmitter(const SimEventEmitter&) = delete;
    SimEventEmitter& operator=(const SimEventEmitter&) = delete;

    /**
     * @brief Serializes and sends a simulation telemetry event datagram.
     */
    void emit(
        std::string_view type,
        std::string_view source,
        std::string_view target,
        std::string_view channel,
        std::string_view status,
        Common::Compat::span<const std::byte> payload) const;

    /**
     * @brief Sanitizes raw payload bytes into printable ASCII (up to `maxLen` bytes).
     */
    [[nodiscard]] static std::string sanitizePayload(
        Common::Compat::span<const std::byte> payload,
        std::size_t maxLen,
        bool preserveWhitespace = false);

private:
    std::string m_eventHost;
    int m_eventPort { 8092 };
    int m_eventFd { -1 };
};

} // namespace Proxy::Backend::Sim
