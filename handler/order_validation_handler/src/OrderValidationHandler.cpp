#include "OrderValidationHandler.hpp"
#include "backend/IBackend.hpp"
#include "backend/message/MessageView.hpp"
#include "common/memory/SmallSpanBuffer.hpp"
#include "log/Log.hpp"
#include "validation/OrderValidator.hpp"

#if defined(PROXY_HAS_PUGIXML) && PROXY_HAS_PUGIXML
#include "core/serialization/xml/XmlSerializer.hpp"
#elif defined(PROXY_HAS_XERCES) && PROXY_HAS_XERCES
#include "core/serialization/xml/XercesSerializer.hpp"
#endif

#include <algorithm>
#include <string_view>

namespace Proxy::Handler {

OrderValidationHandler::~OrderValidationHandler() = default;

std::optional<Proxy::Model::Order> OrderValidationHandler::parseOrder(Common::Compat::span<const std::byte> xmlData) const
{
    if (xmlData.empty()) {
        return std::nullopt;
    }

    std::string_view xmlStr(reinterpret_cast<const char*>(xmlData.data()), xmlData.size());
#if defined(PROXY_HAS_PUGIXML) && PROXY_HAS_PUGIXML
    return Core::Serialization::Xml::XmlDeserializer<Proxy::Model::Order>::deserialize(xmlStr, { .rootName = "order" });
#elif defined(PROXY_HAS_XERCES) && PROXY_HAS_XERCES
    return Core::Serialization::Xml::XercesDeserializer<Proxy::Model::Order>::deserialize(xmlStr, { .rootName = "order" });
#else
    (void)xmlStr;
    return std::nullopt;
#endif
}

bool OrderValidationHandler::validateOrder(const Proxy::Model::Order& order) const
{
    return Validation::OrderValidator::validate(order);
}

Backend::MessageResult OrderValidationHandler::onMessageReceived(std::string_view channelName, const Backend::MessageView& message)
{
    auto order = parseOrder(message.payload());
    if (!order.has_value()) {
        PROXY_LOG_WARN("Message from '{}' ({} bytes) failed XML deserialization to Order. Discarding.",
            channelName, message.payload().size());
        return Backend::Dropped {
            .reason = "Failed XML deserialization to Order",
            .errorCode = 400
        };
    }

    if (!validateOrder(*order)) {
        PROXY_LOG_WARN("Order for customer '{}' / item '{}' / qty {} failed domain validation. Discarding.",
            order->customer, order->item, order->quantity);
        return Backend::Dropped {
            .reason = "Failed domain business rules validation (customer/item/qty)",
            .errorCode = 422
        };
    }

    if (!hasOutputChannel()) {
        PROXY_LOG_WARN("No output channel is available for forwarding");
        return Backend::Dropped {
            .reason = "No output channel available for forwarding",
            .errorCode = 500
        };
    }

    PROXY_LOG_DEBUG("Order validated for customer '{}', item '{}', qty {}. Forwarding to '{}'...",
        order->customer, order->item, order->quantity, outputChannel().name());
    return forwardTo(outputChannel(), message);
}

void OrderValidationHandler::onBatchReceived(
    std::string_view channelName,
    Common::Compat::span<const Backend::MessageView> messages,
    Common::Compat::span<Backend::MessageResult> outResults)
{
    if (messages.empty()) {
        return;
    }

    Common::Memory::SmallSpanBuffer<std::size_t, 64> validIndices(messages.size());
    std::size_t validCount = 0;
    const auto count = std::min(messages.size(), outResults.size());

    for (std::size_t i = 0; i < count; ++i) {
        const auto& msg = messages[i];
        auto order = parseOrder(msg.payload());
        if (!order.has_value()) {
            PROXY_LOG_WARN("Message from '{}' ({} bytes) failed XML deserialization. Discarding.",
                channelName, msg.payload().size());
            outResults[i] = Backend::Dropped {
                .reason = "Failed XML deserialization to Order",
                .errorCode = 400
            };
            continue;
        }

        if (!validateOrder(*order)) {
            PROXY_LOG_WARN("Order for customer '{}' / item '{}' / qty {} failed domain validation. Discarding.",
                order->customer, order->item, order->quantity);
            outResults[i] = Backend::Dropped {
                .reason = "Failed domain business rules validation (customer/item/qty)",
                .errorCode = 422
            };
            continue;
        }

        if (hasOutputChannel()) {
            validIndices[validCount++] = i;
        } else {
            outResults[i] = Backend::Dropped {
                .reason = "No output channel available for forwarding",
                .errorCode = 500
            };
        }
    }

    if (validCount > 0 && hasOutputChannel()) {
        forwardSelectedBatchTo(outputChannel(), messages, validIndices.span(validCount), outResults);
    }
}

} // namespace Proxy::Handler
