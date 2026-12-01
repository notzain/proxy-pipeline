#include "common/diagnostics/RateLimitedLogging.hpp"
#include "log/Log.hpp"
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <thread>

TEST_CASE("Common::Diagnostics samples repeated log events with a bounded cadence", "[diagnostics]")
{
    CHECK(Common::Diagnostics::shouldLogEventCount(1));
    CHECK(Common::Diagnostics::shouldLogEventCount(8));
    CHECK_FALSE(Common::Diagnostics::shouldLogEventCount(9));
    CHECK_FALSE(Common::Diagnostics::shouldLogEventCount(1023));
    CHECK(Common::Diagnostics::shouldLogEventCount(1024));
    CHECK(Common::Diagnostics::shouldLogEventCount(2048));
}

TEST_CASE("Proxy::Log::Detail::shouldLogEvery throttles by time interval", "[diagnostics][log]")
{
    std::atomic<std::int64_t> lastLogNs { 0 };
    CHECK(Proxy::Log::Detail::shouldLogEvery(lastLogNs, std::chrono::milliseconds(50)));
    CHECK_FALSE(Proxy::Log::Detail::shouldLogEvery(lastLogNs, std::chrono::milliseconds(50)));

    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    CHECK(Proxy::Log::Detail::shouldLogEvery(lastLogNs, std::chrono::milliseconds(50)));

    // Macro smoke test
    for (int i = 0; i < 5; ++i) {
        PROXY_LOG_WARN_EVERY(std::chrono::seconds(5), "Throttled warning {}", i);
    }
}
