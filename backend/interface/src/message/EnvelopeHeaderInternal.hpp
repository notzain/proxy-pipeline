#pragma once

#include "backend/message/EnvelopeHeader.hpp"
#include <cstddef>
#include <cstdint>
#include <limits>

namespace Backend::Detail {

inline constexpr std::uint8_t MinSupportedEnvelopeVersion = 1;
inline constexpr std::uint8_t MaxSupportedEnvelopeVersion = 1;

[[nodiscard]] inline bool isEnvelopeSizeValid(std::size_t metadataSize, std::size_t payloadSize) noexcept
{
    if (metadataSize > std::numeric_limits<std::uint16_t>::max()
        || payloadSize > std::numeric_limits<std::uint32_t>::max()
        || metadataSize > MaxEnvelopeFrameBytes - sizeof(EnvelopeHeader)) {
        return false;
    }
    return payloadSize <= MaxEnvelopeFrameBytes - sizeof(EnvelopeHeader) - metadataSize;
}

std::size_t writeEnvelopeHeaderWithVersion(
    Common::Compat::span<std::byte> destination,
    ProtocolId protocol,
    std::uint16_t metadataLength,
    std::uint32_t payloadLength,
    Common::Compat::UtcTimePoint timestamp,
    std::uint8_t version) noexcept;

} // namespace Backend::Detail
