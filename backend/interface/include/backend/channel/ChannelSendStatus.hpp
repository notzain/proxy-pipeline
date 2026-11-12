#pragma once

#include <cstdint>
#include <string_view>

namespace Backend {

/**
 * @brief Detailed disposition of a message transmission attempt across an IOutputChannel.
 */
enum class ChannelSendStatus : std::uint8_t {
    Success = 0, ///< Message successfully enqueued/transmitted within normal capacity bounds.
    HighWatermarkReached = 1, ///< Message accepted, but channel buffer is at or above the high watermark threshold.
    QueueFull = 2, ///< Message dropped or rejected because channel buffer is saturated.
    FatalError = 3 ///< Unrecoverable transport or I/O failure.
};

/**
 * @brief Returns a human-readable string representation of ChannelSendStatus.
 */
[[nodiscard]] constexpr std::string_view toString(ChannelSendStatus status) noexcept
{
    switch (status) {
    case ChannelSendStatus::Success:
        return "Success";
    case ChannelSendStatus::HighWatermarkReached:
        return "HighWatermarkReached";
    case ChannelSendStatus::QueueFull:
        return "QueueFull";
    case ChannelSendStatus::FatalError:
        return "FatalError";
    }
    return "Unknown";
}

/**
 * @brief Returns true if the message was accepted by the transport (either Success or HighWatermarkReached).
 */
[[nodiscard]] constexpr bool isAccepted(ChannelSendStatus status) noexcept
{
    return status == ChannelSendStatus::Success || status == ChannelSendStatus::HighWatermarkReached;
}

} // namespace Backend
