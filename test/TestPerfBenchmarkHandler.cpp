#include "PerfBenchmarkHandler.hpp"
#include "backend/message/MessageView.hpp"
#include "common/compat/Time.hpp"
#include "common/types/Variant.hpp"
#include "core/config/Configuration.hpp"
#include "core/simulation/SimulationBackend.hpp"
#include "core/threading/DedicatedThreadStrategy.hpp"
#include "core/threading/SequentialStrategy.hpp"
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <thread>
#include <vector>

namespace {

Backend::MessageView makeMessage(std::string_view payload, std::uint64_t timestampNs = 0)
{
    const Common::Compat::span<const std::byte> bytes(
        reinterpret_cast<const std::byte*>(payload.data()),
        payload.size());
    return Backend::MessageView(bytes, bytes, timestampNs);
}

} // namespace

TEST_CASE("PerfBenchmarkHandler configuration defaults and validation", "[handler][perf]")
{
    Core::Simulation::SimulationBackend backend;
    Proxy::Handler::PerfBenchmarkHandler handler(backend);

    Core::Config::Configuration defaultCfg;
    defaultCfg.set("input_channels", std::vector<std::string> { "in_ch" });
    REQUIRE(handler.configure(defaultCfg));
    CHECK(handler.reportIntervalMs() == 1000);
    CHECK(handler.targetCount() == 0);
    CHECK_FALSE(handler.exitOnTarget());
    CHECK(handler.role() == Core::Handler::HandlerRole::ExternalEgress);

    Core::Config::Configuration customCfg;
    customCfg.set("input_channels", std::vector<std::string> { "in_ch" });
    customCfg.set("perf.interval_ms", "250");
    customCfg.set("perf.target_count", "500");
    customCfg.set("perf.exit_on_target", "true");
    REQUIRE(handler.configure(customCfg));
    CHECK(handler.reportIntervalMs() == 250);
    CHECK(handler.targetCount() == 500);
    CHECK(handler.exitOnTarget());

    Core::Config::Configuration invalidCfg;
    invalidCfg.set("input_channels", std::vector<std::string> { "in_ch" });
    invalidCfg.set("perf.interval_ms", "0");
    CHECK_FALSE(handler.configure(invalidCfg));
}

TEST_CASE("PerfBenchmarkHandler tracks single messages, batches, latency, and target summary", "[handler][perf]")
{
    Core::Simulation::SimulationBackend backend;
    Proxy::Handler::PerfBenchmarkHandler handler(backend);

    Core::Config::Configuration cfg;
    cfg.set("input_channels", std::vector<std::string> { "in_ch" });
    cfg.set("perf.interval_ms", "50");
    cfg.set("perf.target_count", "4");
    REQUIRE(handler.configure(cfg));

    const std::uint64_t pastNs = Common::Compat::toEpochNs(Common::Compat::nowUtc()) - 1'000'000ULL;

    const auto r1 = handler.onMessageReceived("in_ch", makeMessage("hello", pastNs));
    CHECK(r1.is<Backend::Consumed>());
    CHECK(handler.totalReceived() == 1);
    CHECK(handler.totalBytes() == 5);
    CHECK(handler.latencySamples() == 1);
    CHECK(handler.latencySumNs() >= 1'000'000ULL);
    CHECK_FALSE(handler.summaryPrinted());

    std::vector<Backend::MessageView> batch {
        makeMessage("world!", pastNs),
        makeMessage("1234", 0), // zero timestamp should not count as a latency sample
        makeMessage("abcdefgh", pastNs)
    };
    std::vector<Backend::MessageResult> results(batch.size());
    handler.onBatchReceived("in_ch", batch, results);

    for (const auto& res : results) {
        CHECK(res.is<Backend::Consumed>());
    }

    CHECK(handler.totalReceived() == 4);
    CHECK(handler.totalBytes() == 5 + 6 + 4 + 8);
    CHECK(handler.latencySamples() == 3);
    CHECK(handler.summaryPrinted());

    // Subsequent messages should not re-trigger summary
    const auto r5 = handler.onMessageReceived("in_ch", makeMessage("extra", pastNs));
    CHECK(r5.is<Backend::Consumed>());
    CHECK(handler.totalReceived() == 5);
    CHECK(handler.summaryPrinted());
}

TEST_CASE("PerfBenchmarkHandler step returns RepeatEvery and resets window", "[handler][perf]")
{
    Core::Simulation::SimulationBackend backend;
    Proxy::Handler::PerfBenchmarkHandler handler(backend);

    Core::Config::Configuration cfg;
    cfg.set("input_channels", std::vector<std::string> { "in_ch" });
    cfg.set("perf.interval_ms", "20");
    REQUIRE(handler.configure(cfg));

    (void)handler.onMessageReceived("in_ch", makeMessage("payload", 0));
    std::this_thread::sleep_for(std::chrono::milliseconds(25));

    const auto action = handler.step();
    REQUIRE(action.is<Core::Handler::RepeatEvery>());
    const auto repeat = action.get<Core::Handler::RepeatEvery>();
    REQUIRE(repeat.has_value());
    CHECK(repeat->get().interval == std::chrono::milliseconds(20));
}

TEST_CASE("PerfBenchmarkHandler human-readable formatting", "[handler][perf]")
{
    using H = Proxy::Handler::PerfBenchmarkHandler;

    CHECK(H::formatUint64Grouped(0) == "0");
    CHECK(H::formatUint64Grouped(999) == "999");
    CHECK(H::formatUint64Grouped(10'000) == "10'000");
    CHECK(H::formatUint64Grouped(1'234'567) == "1'234'567");
    CHECK(H::formatDoubleGrouped(344'786.0, 1) == "344'786.0");

    CHECK(H::formatBytes(60.0) == "60 B");
    CHECK(H::formatBytes(6900.0) == "6.74 KiB");
    CHECK(H::formatBytes(2.5 * 1024.0 * 1024.0) == "2.50 MiB");
    CHECK(H::formatBandwidth(32.88 * 1024.0 * 1024.0) == "32.88 MiB/s");

    CHECK(H::formatDurationNs(450.0) == "450 ns");
    CHECK(H::formatDurationNs(145'200.0) == "145.20 µs");
    CHECK(H::formatDurationNs(12'652'000.0) == "12.65 ms");
    CHECK(H::formatDurationNs(1'500'000'000.0) == "1.50 s");
}

namespace {

class RepeatNeverGenerator final : public Core::Handler::IHandler {
public:
    explicit RepeatNeverGenerator(::Backend::IBackend& backend) noexcept
        : Core::Handler::IHandler(backend, Core::Handler::TopologySpec::source())
    {
    }

    Core::Handler::StepAction step() override
    {
        ++stepCalls;
        return Core::Handler::RepeatNever { };
    }

    std::atomic<int> stepCalls { 0 };
};

} // namespace

TEST_CASE("DedicatedThreadStrategy and SequentialStrategy stay alive on RepeatNever until stop()", "[handler][perf][threading]")
{
    for (const bool useDedicated : { true, false }) {
        Core::Simulation::SimulationBackend backend;
        RepeatNeverGenerator handler(backend);
        Core::Config::Configuration cfg;
        cfg.set("output_channels", std::vector<std::string> { "out_ch" });
        REQUIRE(handler.configure(cfg));

        std::unique_ptr<Core::Threading::IExecutionStrategy> strategy;
        if (useDedicated) {
            strategy = std::make_unique<Core::Threading::DedicatedThreadStrategy>();
        } else {
            strategy = std::make_unique<Core::Threading::SequentialStrategy>();
        }

        strategy->start(handler);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));

        CHECK(handler.stepCalls.load() == 1);
        CHECK(strategy->isRunning());

        strategy->stop();
        strategy->wait();
        CHECK_FALSE(strategy->isRunning());
    }
}

namespace {

struct FakeTierLease {
    static void settle(void*, Backend::Settlement) noexcept { }
    static std::string_view describe(const void*) noexcept { return "shm:tier2(slab)"; }
};

} // namespace

TEST_CASE("PerfBenchmarkHandler detects backing from lease or backend type", "[handler][perf]")
{
    Core::Simulation::SimulationBackend backend;

    // Fallback to backend RTTI when no lease is attached
    {
        Proxy::Handler::PerfBenchmarkHandler handler(backend);
        Core::Config::Configuration cfg;
        cfg.set("input_channels", std::vector<std::string> { "in_ch" });
        REQUIRE(handler.configure(cfg));
        CHECK(handler.detectedBacking() == "sim");
        (void)handler.onMessageReceived("in_ch", makeMessage("hello", 0));
        CHECK(handler.detectedBacking() == "sim");
    }

    // Prefer Lease::describeBacking() when a lease is attached
    {
        Proxy::Handler::PerfBenchmarkHandler handler(backend);
        Core::Config::Configuration cfg;
        cfg.set("input_channels", std::vector<std::string> { "in_ch" });
        REQUIRE(handler.configure(cfg));

        FakeTierLease fakeCtx;
        auto lease = Backend::Lease::make<FakeTierLease, &FakeTierLease::settle, nullptr, &FakeTierLease::describe>(&fakeCtx);
        CHECK(lease.describeBacking() == "shm:tier2(slab)");

        auto msg = makeMessage("hello", 0);
        msg.attachLease(Common::Memory::Borrow<Backend::Lease>(lease));
        (void)handler.onMessageReceived("in_ch", msg);
        CHECK(handler.detectedBacking() == "shm:tier2(slab)");
    }
}
