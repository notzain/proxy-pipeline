#pragma once

#include "backend/memory/BufferSlot.hpp"
#include "backend/memory/Lease.hpp"
#include "backend/message/MessageView.hpp"
#include "backend/message/PayloadFormat.hpp"
#include "common/compat/Span.hpp"
#include "core/handler/IHandler.hpp"
#include "core/threading/MessageTask.hpp"
#include <cstddef>
#include <mutex>
#include <optional>
#include <string_view>

namespace Core::Threading::Detail {

/**
 * @brief Validates envelopes and dispatches a received batch of `BufferSlot`s directly to the handler,
 *        settling ownership leases without requiring an intermediate ParallelArray in the caller.
 */
void dispatchReceivedSlots(
    Handler::IHandler& handler,
    std::string_view channelName,
    Common::Compat::span<::Backend::BufferSlot> slots,
    std::size_t& invalidEnvelopeCount,
    std::mutex* handlerMutex = nullptr);

/**
 * @brief Validates envelopes (reusing cached pre-parsed views when present) and dispatches a contiguous batch
 *        of `MessageTask`s from the same channel directly to the handler, settling ownership leases.
 */
void dispatchReceivedTasks(
    Handler::IHandler& handler,
    std::string_view channelName,
    Common::Compat::span<const MessageTask> tasks,
    std::size_t& invalidEnvelopeCount,
    std::mutex* handlerMutex = nullptr);

/**
 * @brief Validates envelopes and dispatches a received batch to the handler, settling ownership leases.
 *
 * Leases of messages with invalid envelopes are rejected. Leases of valid messages are moved into
 * IHandler::processBatch(), which settles them from the handler results.
 */
void dispatchReceivedBatch(
    Handler::IHandler& handler,
    std::string_view channelName,
    Common::Compat::span<const Common::Compat::span<const std::byte>> rawMessages,
    Common::Compat::span<const ::Backend::PayloadFormat> formats,
    Common::Compat::span<::Backend::Lease> leases,
    std::size_t& invalidEnvelopeCount,
    std::mutex* handlerMutex,
    Common::Compat::span<const std::optional<::Backend::MessageView>> preParsedViews = { });

} // namespace Core::Threading::Detail
