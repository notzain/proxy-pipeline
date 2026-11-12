#include "backend/channel/ChannelSendStatus.hpp"
#include <catch2/catch_test_macros.hpp>

TEST_CASE("ChannelSendStatus enum properties and helpers", "[backend][channel][backpressure]")
{
    using Backend::ChannelSendStatus;

    SECTION("isAccepted returns true for Success and HighWatermarkReached")
    {
        REQUIRE(Backend::isAccepted(ChannelSendStatus::Success));
        REQUIRE(Backend::isAccepted(ChannelSendStatus::HighWatermarkReached));
        REQUIRE_FALSE(Backend::isAccepted(ChannelSendStatus::QueueFull));
        REQUIRE_FALSE(Backend::isAccepted(ChannelSendStatus::FatalError));
    }

    SECTION("toString returns correct human-readable names")
    {
        REQUIRE(Backend::toString(ChannelSendStatus::Success) == "Success");
        REQUIRE(Backend::toString(ChannelSendStatus::HighWatermarkReached) == "HighWatermarkReached");
        REQUIRE(Backend::toString(ChannelSendStatus::QueueFull) == "QueueFull");
        REQUIRE(Backend::toString(ChannelSendStatus::FatalError) == "FatalError");
    }
}
