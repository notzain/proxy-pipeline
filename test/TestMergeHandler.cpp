#include "MergeHandler.hpp"
#include "backend/IBackend.hpp"
#include "backend/channel/IInputChannel.hpp"
#include "backend/channel/IOutputChannel.hpp"
#include "backend/message/EnvelopeEncoder.hpp"
#include "backend/message/MessageView.hpp"
#include "core/config/Configuration.hpp"
#include "core/simulation/SimulationBackend.hpp"
#include <catch2/catch_test_macros.hpp>
#include <string>
#include <vector>

TEST_CASE("MergeHandler configuration requires array of strings", "[handler][merge]")
{
    Core::Simulation::SimulationBackend backend;

    SECTION("Configured via array of strings in JSON")
    {
        Proxy::Handler::MergeHandler merger(backend);
        std::string jsonStr = R"({
            "input_channels": ["ch_in_1", "ch_in_2", "ch_in_3"],
            "output_channels": ["ch_out_unified"]
        })";
        auto config = Core::Config::Configuration::fromJson(jsonStr);
        REQUIRE(config.has_value());
        REQUIRE(merger.configure(*config));

        CHECK(backend.channels().inputChannelCount() == 3);
        CHECK(backend.channels().findInputChannel("ch_in_1") != nullptr);
        CHECK(backend.channels().findInputChannel("ch_in_2") != nullptr);
        CHECK(backend.channels().findInputChannel("ch_in_3") != nullptr);

        auto* outChannel = backend.channels().findOutputChannel("ch_out_unified");
        REQUIRE(outChannel != nullptr);
        CHECK(outChannel->name() == "ch_out_unified");
    }

    SECTION("Fails when input_channels is absent or empty")
    {
        Proxy::Handler::MergeHandler merger(backend);

        Core::Config::Configuration emptyConfig;
        CHECK_FALSE(merger.configure(emptyConfig));

        auto emptyArrConfig = Core::Config::Configuration::fromJson(R"({
            "input_channels": [],
            "output_channels": ["ch_out_unified"]
        })");
        REQUIRE(emptyArrConfig.has_value());
        CHECK_FALSE(merger.configure(*emptyArrConfig));
    }

    SECTION("Returns Dropped(503) when downstream output channel send fails")
    {
        class FailingOutputChannel : public Backend::IOutputChannel {
        public:
            explicit FailingOutputChannel(std::string name)
                : Backend::IOutputChannel(std::move(name))
            {
            }
            bool send(Common::Compat::span<const std::byte>) override
            {
                return false;
            }
        };

        Proxy::Handler::MergeHandler merger(backend);
        auto config = Core::Config::Configuration::fromJson(R"({
            "input_channels": ["ch_in_1"],
            "output_channels": ["ch_out_fail"]
        })");
        REQUIRE(config.has_value());
        backend.channels().registerOutputChannel(std::make_unique<FailingOutputChannel>("ch_out_fail"));
        REQUIRE(merger.configure(*config));

        const std::string payload = "test_msg";
        auto frame = Backend::EnvelopeEncoder::packRaw(
            Common::Compat::span<const std::byte>(reinterpret_cast<const std::byte*>(payload.data()), payload.size()))
                         .value();
        auto view = Backend::MessageView::from(frame);
        REQUIRE(view.has_value());

        auto singleResult = merger.onMessageReceived("ch_in_1", *view);
        REQUIRE(singleResult.is<Backend::Dropped>());
        CHECK(singleResult.get<Backend::Dropped>()->get().errorCode == 503);

        std::array<Backend::MessageView, 2> batchViews { *view, *view };
        std::array<Backend::MessageResult, 2> batchResults;
        merger.onBatchReceived("ch_in_1", batchViews, batchResults);
        CHECK(batchResults[0].is<Backend::Dropped>());
        CHECK(batchResults[1].is<Backend::Dropped>());
    }
}
