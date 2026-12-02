#pragma once

#include "backend/message/MessageResult.hpp"
#include "common/compat/Span.hpp"
#include <cstddef>
#include <string_view>

namespace Backend {

/**
 * @brief Optional observer interface for tracing handler lifecycle and per-message outcomes.
 *
 * Decouples simulation/tracing concerns from `IBackend` so production transport backends
 * carry zero simulation hooks.
 */
class IMessageObserver {
public:
    virtual ~IMessageObserver() = default;

    /**
     * @brief Invoked once all channels are bound and the handler execution loop has started.
     */
    virtual void onHandlerStarted() { }

    /**
     * @brief Reports the outcome of processing a single message in a handler.
     */
    virtual void onMessageResult(
        std::string_view inputChannel,
        Common::Compat::span<const std::byte> rawMessage,
        const MessageResult& result)
        = 0;
};

} // namespace Backend
