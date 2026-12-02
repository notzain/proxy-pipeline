#include "OrderValidationHandler.hpp"
#include "backend/message/EnvelopeEncoder.hpp"
#include "backend/message/MessageView.hpp"
#include "common/memory/ByteView.hpp"
#include "core/simulation/SimulationBackend.hpp"
#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_test_macros.hpp>
#include <memory>
#include <string>
#include <vector>

namespace {

class TestMockOutputChannel : public Backend::IOutputChannel {
public:
    explicit TestMockOutputChannel(std::string name)
        : Backend::IOutputChannel(std::move(name))
    {
    }

    using Backend::IOutputChannel::send;
    using Backend::IOutputChannel::sendBatch;

    bool send(Common::Compat::span<const std::byte> message) override
    {
        auto optView = Backend::MessageView::from(message);
        std::string str = optView
            ? std::string(reinterpret_cast<const char*>(optView->payload().data()), optView->payload().size())
            : std::string(reinterpret_cast<const char*>(message.data()), message.size());
        m_sentMessages.push_back(std::move(str));
        return true;
    }

    [[nodiscard]] const std::vector<std::string>& sentMessages() const
    {
        return m_sentMessages;
    }

private:
    std::vector<std::string> m_sentMessages;
};

} // namespace

TEST_CASE("OrderValidationHandler deserialization and domain validation", "[order_validation]")
{
    Core::Simulation::SimulationBackend backend;
    Proxy::Handler::OrderValidationHandler handler(backend);
    auto mockOut = std::make_unique<TestMockOutputChannel>("validated_orders");
    auto* mockOutPtr = mockOut.get();
    handler.setOutputChannel(backend.channels().registerOutputChannel(std::move(mockOut)));

    SECTION("Valid order passes deserialization and validation")
    {
        std::string validXml = "<order><customer>Alice Smith</customer><item>Widget-Pro</item><quantity>42</quantity></order>";
        Common::Memory::ByteView span(validXml);

        auto parsed = handler.parseOrder(span);
        REQUIRE(parsed.has_value());
        CHECK(parsed->customer == "Alice Smith");
        CHECK(parsed->item == "Widget-Pro");
        CHECK(parsed->quantity == 42);

        CHECK(handler.validateOrder(*parsed));

        auto env = Backend::EnvelopeEncoder::packRaw(span).value();
        auto view = Backend::MessageView::from(env);
        REQUIRE(view.has_value());
        handler.onMessageReceived("input_ch", *view);
        REQUIRE(mockOutPtr->sentMessages().size() == 1);
        CHECK(mockOutPtr->sentMessages()[0] == validXml);
    }

    SECTION("Invalid XML syntax fails deserialization")
    {
        std::string malformedXml = "<order><customer>Alice<item></order>";
        Common::Memory::ByteView span(malformedXml);

        auto parsed = handler.parseOrder(span);
        CHECK_FALSE(parsed.has_value());

        auto env = Backend::EnvelopeEncoder::packRaw(span).value();
        auto view = Backend::MessageView::from(env);
        REQUIRE(view.has_value());
        handler.onMessageReceived("input_ch", *view);
        CHECK(mockOutPtr->sentMessages().empty());
    }

    SECTION("Empty payload is rejected")
    {
        Common::Memory::ByteView span { };
        auto parsed = handler.parseOrder(span);
        CHECK_FALSE(parsed.has_value());

        auto env = Backend::EnvelopeEncoder::packRaw(span).value();
        auto view = Backend::MessageView::from(env);
        REQUIRE(view.has_value());
        handler.onMessageReceived("input_ch", *view);
        CHECK(mockOutPtr->sentMessages().empty());
    }

    SECTION("Customer name validation failures")
    {
        Proxy::Model::Order shortCustomer { .customer = "A", .item = "Gadget", .quantity = 5 };
        CHECK_FALSE(handler.validateOrder(shortCustomer));

        Proxy::Model::Order invalidCharCustomer { .customer = "Alice123!", .item = "Gadget", .quantity = 5 };
        CHECK_FALSE(handler.validateOrder(invalidCharCustomer));
    }

    SECTION("Item validation failures")
    {
        Proxy::Model::Order shortItem { .customer = "Alice", .item = "X", .quantity = 5 };
        CHECK_FALSE(handler.validateOrder(shortItem));

        Proxy::Model::Order invalidCharItem { .customer = "Alice", .item = "Widget@#$", .quantity = 5 };
        CHECK_FALSE(handler.validateOrder(invalidCharItem));
    }

    SECTION("Quantity validation failures")
    {
        Proxy::Model::Order zeroQty { .customer = "Alice", .item = "Gadget", .quantity = 0 };
        CHECK_FALSE(handler.validateOrder(zeroQty));

        Proxy::Model::Order excessiveQty { .customer = "Alice", .item = "Gadget", .quantity = 10001 };
        CHECK_FALSE(handler.validateOrder(excessiveQty));
    }

    SECTION("Handler discards messages that fail domain criteria")
    {
        std::string invalidOrderXml = "<order><customer>A</customer><item>Widget</item><quantity>5</quantity></order>";
        Common::Memory::ByteView span(invalidOrderXml);

        auto env = Backend::EnvelopeEncoder::packRaw(span).value();
        auto view = Backend::MessageView::from(env);
        REQUIRE(view.has_value());
        handler.onMessageReceived("input_ch", *view);
        CHECK(mockOutPtr->sentMessages().empty());
    }
}

TEST_CASE("OrderValidationHandler Catch2 Benchmarks", "[!benchmark][order_validation]")
{
    Core::Simulation::SimulationBackend backend;
    Proxy::Handler::OrderValidationHandler handler(backend);
    auto mockOut = std::make_unique<TestMockOutputChannel>("bench_out");
    handler.setOutputChannel(backend.channels().registerOutputChannel(std::move(mockOut)));

    std::string validXml = "<order><customer>Alice Smith</customer><item>Widget-Pro</item><quantity>42</quantity></order>";
    Common::Memory::ByteView span(validXml);

    Proxy::Model::Order preParsedOrder {
        .customer = "Alice Smith",
        .item = "Widget-Pro",
        .quantity = 42
    };

    BENCHMARK("Order XML Deserialization")
    {
        return handler.parseOrder(span);
    };

    BENCHMARK("Order Domain Validation")
    {
        return handler.validateOrder(preParsedOrder);
    };

    BENCHMARK("Order Full Ingress Pipeline")
    {
        auto env = Backend::EnvelopeEncoder::packRaw(span).value();
        auto view = *Backend::MessageView::from(env);
        handler.onMessageReceived("bench_in", view);
    };
}
