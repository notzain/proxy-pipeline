#pragma once

#include "backend/channel/IInputChannel.hpp"
#include "backend/message/IngressFrame.hpp"
#include "common/compat/Span.hpp"
#include "core/handler/IHandler.hpp"
#include <cstddef>
#include <mutex>
#include <string_view>

namespace Core::Threading::Detail {

struct ChannelPollOutcome {
    std::size_t receivedCount { 0 };
    bool keepRunning { true };
    bool fatalError { false };
};

/**
 * @brief Polls a single batch of `IngressFrame`s from @p channel, handling ingress-pause backoff
 *        and logging terminal channel errors.
 */
[[nodiscard]] ChannelPollOutcome pollChannelBatch(
    ::Backend::IInputChannel& channel,
    Common::Compat::span<::Backend::IngressFrame> frames,
    Handler::IHandler::Timeout timeout);

/**
 * @brief Validates envelopes and dispatches a received batch of `IngressFrame`s to the handler,
 *        settling ownership leases.
 */
void dispatchFrames(
    Handler::IHandler& handler,
    std::string_view channelName,
    Common::Compat::span<const ::Backend::IngressFrame> frames,
    std::size_t& invalidEnvelopeCount,
    std::mutex* handlerMutex = nullptr);

} // namespace Core::Threading::Detail
