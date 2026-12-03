#pragma once

#include "common/compat/Span.hpp"
#include <cstddef>
#include <cstdint>
#include <optional>

namespace Proxy::Backend::Uds {

/**
 * @brief 8-byte wire header framing each message on a `SOCK_STREAM` UDS connection.
 *
 * Layout (big-endian):
 * - Bytes [0..3]: Magic `'U','D','S','1'` (`0x55445331`) to detect stream desync or protocol mismatch.
 * - Bytes [4..7]: `payloadLength` (`uint32_t`, up to 4 GiB).
 */
struct UdsStreamHeader {
    static constexpr std::uint32_t Magic = 0x55445331U; // "UDS1"
    static constexpr std::size_t WireSize = 8;

    std::uint32_t payloadLength { 0 };

    /**
     * @brief Serializes this header into @p dst (must be at least `WireSize` bytes).
     */
    void encode(Common::Compat::span<std::byte> dst) const noexcept;

    /**
     * @brief Deserializes and validates a header from @p src (must be at least `WireSize` bytes).
     *
     * @return Parsed `UdsStreamHeader`, or `std::nullopt` if the magic bytes do not match.
     */
    [[nodiscard]] static std::optional<UdsStreamHeader> decode(Common::Compat::span<const std::byte> src) noexcept;
};

} // namespace Proxy::Backend::Uds
