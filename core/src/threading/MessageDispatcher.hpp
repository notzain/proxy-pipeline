#pragma once

#include "backend/message/IngressFrame.hpp"
#include "common/compat/Span.hpp"
#include "core/handler/IHandler.hpp"
#include <cstddef>
#include <mutex>
#include <string_view>

namespace Core::Threading::Detail {

/**
 * @brief Validates envelopes (reusing cached pre-parsed views when present) and dispatches a received batch
 *        of `IngressFrame`s directly to the handler, settling ownership leases.
 */
void dispatchFrames(
    Handler::IHandler& handler,
    std::string_view channelName,
    Common::Compat::span<const ::Backend::IngressFrame> frames,
    std::size_t& invalidEnvelopeCount,
    std::mutex* handlerMutex = nullptr);

} // namespace Core::Threading::Detail
