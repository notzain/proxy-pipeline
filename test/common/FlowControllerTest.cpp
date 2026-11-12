#include "common/net/FlowController.hpp"
#include <catch2/catch_test_macros.hpp>

TEST_CASE("FlowController dual-threshold hysteresis transitions", "[common][net][backpressure]")
{
    // Capacity = 100, High = 80 (80%), Low = 50 (50%)
    Common::Net::FlowController fc(100, 0.80, 0.50);

    REQUIRE(fc.capacity() == 100);
    REQUIRE(fc.highWatermark() == 80);
    REQUIRE(fc.lowWatermark() == 50);
    REQUIRE_FALSE(fc.isThrottled());

    SECTION("Normal flow below high watermark")
    {
        REQUIRE_FALSE(fc.update(10));
        REQUIRE_FALSE(fc.isThrottled());
        REQUIRE_FALSE(fc.update(79));
        REQUIRE_FALSE(fc.isThrottled());
    }

    SECTION("High watermark triggers throttling")
    {
        REQUIRE(fc.update(80));
        REQUIRE(fc.isThrottled());

        // Remains throttled while above low watermark (hysteresis)
        REQUIRE(fc.update(70));
        REQUIRE(fc.isThrottled());
        REQUIRE(fc.update(51));
        REQUIRE(fc.isThrottled());
    }

    SECTION("Low watermark clears throttling")
    {
        REQUIRE(fc.update(85));
        REQUIRE(fc.isThrottled());

        // Draining to or below 50 clears backpressure
        REQUIRE_FALSE(fc.update(50));
        REQUIRE_FALSE(fc.isThrottled());

        // Remains unthrottled when rising again until 80
        REQUIRE_FALSE(fc.update(75));
        REQUIRE_FALSE(fc.isThrottled());
    }

    SECTION("Occupancy ratio calculation")
    {
        REQUIRE(fc.occupancyRatio(0) == 0.0);
        REQUIRE(fc.occupancyRatio(50) == 0.5);
        REQUIRE(fc.occupancyRatio(100) == 1.0);
    }
}
