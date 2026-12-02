#pragma once

#include "Order.hpp"
#include "common/compat/Span.hpp"
#include "core/handler/IHandler.hpp"
#include <optional>
#include <string_view>

namespace Proxy::Handler {

/**
 * @brief Handler that parses incoming XML messages into Order models using Core::Serialization
 * and validates domain business rules for Customer, Item, and Quantity fields.
 *
 * Messages that satisfy validation criteria are forwarded to the configured output channel.
 * Messages that fail XML deserialization or semantic validation criteria are rejected.
 */
class OrderValidationHandler : public Core::Handler::IHandler {
public:
    explicit OrderValidationHandler(::Backend::IBackend& backend) noexcept
        : Core::Handler::IHandler(backend, Core::Handler::TopologySpec::pipeline())
    {
    }

    ~OrderValidationHandler() override;

    /**
     * @brief Ingress callback for incoming messages.
     * Deserializes payload to Order model, validates criteria, and forwards valid messages.
     */
    Backend::MessageResult onMessageReceived(std::string_view channelName, const Backend::MessageView& message) override;

    /**
     * @brief Batch ingress callback for incoming messages.
     * Validates orders and forwards valid messages using vectorized batch transmission.
     */
    void onBatchReceived(
        std::string_view channelName,
        Common::Compat::span<const Backend::MessageView> messages,
        Common::Compat::span<Backend::MessageResult> outResults) override;

    /**
     * @brief Deserializes an XML buffer into an Order model.
     */
    [[nodiscard]] std::optional<Proxy::Model::Order> parseOrder(Common::Compat::span<const std::byte> xmlData) const;

    /**
     * @brief Validates an Order instance against domain criteria.
     *
     * Criteria:
     * - customer: non-empty, between 2 and 50 characters, letters/spaces only.
     * - item: non-empty, between 2 and 50 characters.
     * - quantity: strictly greater than 0 and at most 10,000.
     */
    [[nodiscard]] bool validateOrder(const Proxy::Model::Order& order) const;
};

} // namespace Proxy::Handler
