#include "backend/IBackend.hpp"
#include "backend/channel/IInputChannel.hpp"
#include "backend/channel/IOutputChannel.hpp"
#include "backend/message/EnvelopeEncoder.hpp"
#include "backend/message/MessageView.hpp"
#include "core/config/Configuration.hpp"
#include "core/handler/IHandler.hpp"
#include "core/simulation/SimulationBackend.hpp"
#include <catch2/catch_test_macros.hpp>
#include <string>
#include <vector>

namespace {

class TestPipeline : public Core::Handler::IHandler {
public:
    explicit TestPipeline(::Backend::IBackend& backend) noexcept
        : Core::Handler::IHandler(backend, Core::Handler::TopologySpec::pipeline())
    {
    }

    Backend::MessageResult onMessageReceived(std::string_view, const Backend::MessageView& message) override
    {
        if (dropAll) {
            return Backend::Dropped { .reason = "Test drop" };
        }
        outputChannel().send(message);
        return Backend::Forwarded { .channel = outputChannel().name() };
    }

    bool dropAll { false };
};

class TestSink : public Core::Handler::IHandler {
public:
    explicit TestSink(::Backend::IBackend& backend) noexcept
        : Core::Handler::IHandler(backend, Core::Handler::TopologySpec::sink())
    {
    }

    Backend::MessageResult onMessageReceived(std::string_view, const Backend::MessageView& message) override
    {
        receivedCount++;
        return Backend::Consumed { };
    }

    std::size_t receivedCount { 0 };
};

class TestSource : public Core::Handler::IHandler {
public:
    explicit TestSource(::Backend::IBackend& backend) noexcept
        : Core::Handler::IHandler(backend, Core::Handler::TopologySpec::source())
    {
    }
};

class TestFanIn : public Core::Handler::IHandler {
public:
    explicit TestFanIn(::Backend::IBackend& backend) noexcept
        : Core::Handler::IHandler(backend, Core::Handler::TopologySpec::fanIn())
    {
    }
};

class TestFanOut : public Core::Handler::IHandler {
public:
    explicit TestFanOut(::Backend::IBackend& backend) noexcept
        : Core::Handler::IHandler(backend, Core::Handler::TopologySpec::fanOut())
    {
    }
};

} // namespace

TEST_CASE("Topological Base Classes channel enforcement", "[handler][topology]")
{
    Core::Simulation::SimulationBackend backend;

    SECTION("PipelineHandler requires exactly 1 input and 1 output")
    {
        TestPipeline pipe(backend);

        auto validCfg = Core::Config::Configuration::fromJson(R"({
            "input_channels": ["in_1"],
            "output_channels": ["out_1"]
        })");
        REQUIRE(validCfg.has_value());
        REQUIRE(pipe.configure(*validCfg));
        CHECK(pipe.inputChannel().name() == "in_1");
        CHECK(pipe.outputChannel().name() == "out_1");

        auto badInCfg = Core::Config::Configuration::fromJson(R"({
            "input_channels": ["in_1", "in_2"],
            "output_channels": ["out_1"]
        })");
        REQUIRE(badInCfg.has_value());
        CHECK_FALSE(pipe.configure(*badInCfg));

        auto badOutCfg = Core::Config::Configuration::fromJson(R"({
            "input_channels": ["in_1"],
            "output_channels": []
        })");
        REQUIRE(badOutCfg.has_value());
        CHECK_FALSE(pipe.configure(*badOutCfg));
    }

    SECTION("SinkHandler requires 1 input and 0 outputs")
    {
        TestSink sink(backend);

        auto validCfg = Core::Config::Configuration::fromJson(R"({
            "input_channels": ["in_sink"]
        })");
        REQUIRE(validCfg.has_value());
        REQUIRE(sink.configure(*validCfg));
        CHECK(sink.inputChannel().name() == "in_sink");

        auto badOutCfg = Core::Config::Configuration::fromJson(R"({
            "input_channels": ["in_sink"],
            "output_channels": ["out_unexpected"]
        })");
        REQUIRE(badOutCfg.has_value());
        CHECK_FALSE(sink.configure(*badOutCfg));
    }

    SECTION("SourceHandler requires 0 inputs and 1 output")
    {
        TestSource source(backend);

        auto validCfg = Core::Config::Configuration::fromJson(R"({
            "output_channels": ["out_src"]
        })");
        REQUIRE(validCfg.has_value());
        REQUIRE(source.configure(*validCfg));
        CHECK(source.outputChannel().name() == "out_src");

        auto badInCfg = Core::Config::Configuration::fromJson(R"({
            "input_channels": ["in_unexpected"],
            "output_channels": ["out_src"]
        })");
        REQUIRE(badInCfg.has_value());
        CHECK_FALSE(source.configure(*badInCfg));
    }

    SECTION("FanInHandler requires >= 1 inputs and 1 output")
    {
        TestFanIn fanIn(backend);

        auto validCfg = Core::Config::Configuration::fromJson(R"({
            "input_channels": ["in_a", "in_b", "in_c"],
            "output_channels": ["out_merged"]
        })");
        REQUIRE(validCfg.has_value());
        REQUIRE(fanIn.configure(*validCfg));
        CHECK(fanIn.inputChannels().size() == 3);
        CHECK(fanIn.outputChannel().name() == "out_merged");

        auto badOutCfg = Core::Config::Configuration::fromJson(R"({
            "input_channels": ["in_a", "in_b"],
            "output_channels": ["out_1", "out_2"]
        })");
        REQUIRE(badOutCfg.has_value());
        CHECK_FALSE(fanIn.configure(*badOutCfg));
    }

    SECTION("FanOutHandler requires 1 input and >= 1 outputs")
    {
        TestFanOut fanOut(backend);

        auto validCfg = Core::Config::Configuration::fromJson(R"({
            "input_channels": ["in_single"],
            "output_channels": ["out_a", "out_b"]
        })");
        REQUIRE(validCfg.has_value());
        REQUIRE(fanOut.configure(*validCfg));
        CHECK(fanOut.inputChannel().name() == "in_single");
        CHECK(fanOut.outputChannels().size() == 2);

        auto badInCfg = Core::Config::Configuration::fromJson(R"({
            "input_channels": ["in_1", "in_2"],
            "output_channels": ["out_a", "out_b"]
        })");
        REQUIRE(badInCfg.has_value());
        CHECK_FALSE(fanOut.configure(*badInCfg));
    }
}

TEST_CASE("Automatic Reject / DLQ diversion in IHandler::processBatch", "[handler][dlq]")
{
    Core::Simulation::SimulationBackend backend;
    TestPipeline pipe(backend);

    auto cfg = Core::Config::Configuration::fromJson(R"({
        "input_channels": ["pipe_in"],
        "output_channels": ["pipe_out"],
        "reject_channel": "pipe_dlq"
    })");
    REQUIRE(cfg.has_value());
    REQUIRE(pipe.configure(*cfg));
    REQUIRE(pipe.rejectChannel() != nullptr);
    CHECK(pipe.rejectChannel()->name() == "pipe_dlq");

    // Create a mock enveloped payload
    std::string payload = "Bad Message Payload";
    auto span = Common::Compat::as_bytes(Common::Compat::span(payload.data(), payload.size()));
    auto env = Backend::EnvelopeEncoder::packRaw(span).value();
    auto viewOpt = Backend::MessageView::from(env);
    REQUIRE(viewOpt.has_value());

    std::vector<Backend::MessageView> batch = { *viewOpt };

    SECTION("When handler returns Dropped, message is diverted to rejectChannel")
    {
        pipe.dropAll = true;
        pipe.processBatch("pipe_in", batch);

        auto* dlq = backend.channels().findOutputChannel("pipe_dlq");
        REQUIRE(dlq != nullptr);
    }
}
