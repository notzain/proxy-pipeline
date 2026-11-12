#include "backend/channel/ChannelRegistry.hpp"
#include "core/config/Configuration.hpp"
#include "core/simulation/MockInputChannel.hpp"
#include "core/simulation/MockOutputChannel.hpp"
#include "core/simulation/SimulationBackend.hpp"
#include <catch2/catch_test_macros.hpp>

TEST_CASE("ChannelRegistry manages targeted routes and multi-upstream backpressure", "[backend][channel][registry]")
{
    Core::Simulation::SimulationBackend backend;
    Backend::ChannelRegistry& registry = backend.channels();

    auto inA = std::make_unique<Core::Simulation::MockInputChannel>("in_a");
    auto inB = std::make_unique<Core::Simulation::MockInputChannel>("in_b");
    auto out1 = std::make_unique<Core::Simulation::MockOutputChannel>("out_1");
    auto out2 = std::make_unique<Core::Simulation::MockOutputChannel>("out_2");

    auto bInA = registry.registerInputChannel(std::move(inA));
    auto bInB = registry.registerInputChannel(std::move(inB));
    auto bOut1 = registry.registerOutputChannel(std::move(out1));
    auto bOut2 = registry.registerOutputChannel(std::move(out2));

    auto* pInA = &bInA.get();
    auto* pInB = &bInB.get();
    auto* pOut1 = &bOut1.get();
    auto* pOut2 = &bOut2.get();

    auto* mOut1 = dynamic_cast<Core::Simulation::MockOutputChannel*>(pOut1);
    auto* mOut2 = dynamic_cast<Core::Simulation::MockOutputChannel*>(pOut2);
    mOut1->setBackpressureLimits(5, 2); // capacity=5, high_watermark=2
    mOut2->setBackpressureLimits(5, 2);

    SECTION("Explicit 1-to-1 route pauses only the mapped upstream")
    {
        // Bind in_a -> out_1 ONLY
        registry.bindRoute("in_a", "out_1");

        REQUIRE_FALSE(pInA->isIngressPaused());
        REQUIRE_FALSE(pInB->isIngressPaused());

        std::vector<std::byte> payload = { std::byte { 0x11 } };

        // Send 1 to out_1: healthy
        pOut1->send(payload);
        REQUIRE_FALSE(pInA->isIngressPaused());
        REQUIRE_FALSE(pInB->isIngressPaused());

        // Send 2 to out_1: triggers HighWatermarkReached!
        pOut1->send(payload);
        // in_a is paused, but in_b remains completely flowing!
        REQUIRE(pInA->isIngressPaused());
        REQUIRE_FALSE(pInB->isIngressPaused());

        // Clear out_1 and send again: clears backpressure on in_a
        mOut1->clear();
        pOut1->send(payload);
        REQUIRE_FALSE(pInA->isIngressPaused());
        REQUIRE_FALSE(pInB->isIngressPaused());
    }

    SECTION("Multi-upstream fan-in (Merge) pauses all feeding upstreams")
    {
        // Bind BOTH in_a and in_b -> out_1
        registry.bindRoutes({ "in_a", "in_b" }, "out_1");

        std::vector<std::byte> payload = { std::byte { 0x22 } };

        pOut1->send(payload); // msg 1
        REQUIRE_FALSE(pInA->isIngressPaused());
        REQUIRE_FALSE(pInB->isIngressPaused());

        pOut1->send(payload); // msg 2 -> high watermark!
        // BOTH in_a and in_b are paused:
        REQUIRE(pInA->isIngressPaused());
        REQUIRE(pInB->isIngressPaused());
    }

    SECTION("Unbound channel falls back to pausing all inputs by default")
    {
        // out_2 has NO bindings registered
        std::vector<std::byte> payload = { std::byte { 0x33 } };

        pOut2->send(payload); // msg 1
        pOut2->send(payload); // msg 2 -> high watermark!

        // Safe fallback: pauses all inputs to prevent data loss
        REQUIRE(pInA->isIngressPaused());
        REQUIRE(pInB->isIngressPaused());
    }

    SECTION("Unbound channel with Ignore policy does not pause any inputs")
    {
        registry.setFallbackPolicy(Backend::ChannelRegistry::UnboundFallbackPolicy::Ignore);

        std::vector<std::byte> payload = { std::byte { 0x44 } };

        pOut2->send(payload); // msg 1
        pOut2->send(payload); // msg 2 -> high watermark!

        // Opt-out: unmapped channel does not throttle inputs
        REQUIRE_FALSE(pInA->isIngressPaused());
        REQUIRE_FALSE(pInB->isIngressPaused());
    }

    SECTION("bindInput, bindOutput, and connect configure single and fan-out routes")
    {
        Core::Config::Configuration config;

        // 1-to-1 route via connect
        auto inBorrow1 = registry.bindInput("builder_in_1", config);
        auto outBorrow1 = registry.bindOutput("builder_out_1", config);
        registry.connect(inBorrow1.get(), outBorrow1.get());

        REQUIRE(registry.findInputChannel("builder_in_1") != nullptr);
        REQUIRE(registry.findOutputChannel("builder_out_1") != nullptr);
        CHECK(&outBorrow1.get() == registry.findOutputChannel("builder_out_1"));

        // Fan-out route via connect
        auto inSplit = registry.bindInput("builder_in_split", config);
        auto outA = registry.bindOutput("builder_out_a", config);
        auto outB = registry.bindOutput("builder_out_b", config);
        registry.connect("builder_in_split", { "builder_out_a", "builder_out_b" });

        REQUIRE(registry.findInputChannel("builder_in_split") != nullptr);
        REQUIRE(registry.findOutputChannel("builder_out_a") != nullptr);
        REQUIRE(registry.findOutputChannel("builder_out_b") != nullptr);

        // Pure ingress channel registration via bindInput
        auto inBorrow = registry.bindInput("builder_sink_in", config);
        REQUIRE(registry.findInputChannel("builder_sink_in") != nullptr);
        CHECK(&inBorrow.get() == registry.findInputChannel("builder_sink_in"));

        // Pure egress channel registration via bindOutput
        auto outBorrow2 = registry.bindOutput("builder_sink_out", config);
        REQUIRE(registry.findOutputChannel("builder_sink_out") != nullptr);
        CHECK(&outBorrow2.get() == registry.findOutputChannel("builder_sink_out"));
    }
}
