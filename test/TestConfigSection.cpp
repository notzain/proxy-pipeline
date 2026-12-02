#include "core/config/Configuration.hpp"
#include "core/serialization/TypeTraits.hpp"
#include "core/serialization/ir/Converter.hpp"
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <string>
#include <tuple>

namespace {

enum class ConnectionPolicy {
    Direct,
    Proxied,
    Failover
};

struct SampleNetworkConfig {
    std::string host { "127.0.0.1" };
    int port { 8080 };
    bool enabled { true };
    double timeoutSec { 2.5 };
    ConnectionPolicy policy { ConnectionPolicy::Direct };
};

} // namespace

namespace Core::Serialization {

template <>
struct EnumTraits<ConnectionPolicy> {
    static constexpr auto entries()
    {
        return std::array {
            Core::Serialization::enumEntry("direct", ConnectionPolicy::Direct),
            Core::Serialization::enumEntry("proxied", ConnectionPolicy::Proxied),
            Core::Serialization::enumEntry("failover", ConnectionPolicy::Failover)
        };
    }
};

template <>
struct TypeTraits<SampleNetworkConfig> {
    static constexpr auto fields()
    {
        return std::make_tuple(
            Core::Serialization::field("host", &SampleNetworkConfig::host),
            Core::Serialization::field("port", &SampleNetworkConfig::port),
            Core::Serialization::field("enabled", &SampleNetworkConfig::enabled),
            Core::Serialization::field("timeout_sec", &SampleNetworkConfig::timeoutSec),
            Core::Serialization::field("policy", &SampleNetworkConfig::policy));
    }
};

} // namespace Core::Serialization

TEST_CASE("Reflected config structs loading, defaults, and value semantics", "[config]")
{
    SECTION("Initializes with default values and supports copy/move value semantics")
    {
        SampleNetworkConfig cfg;
        CHECK(cfg.host == "127.0.0.1");
        CHECK(cfg.port == 8080);
        CHECK(cfg.enabled == true);
        CHECK_THAT(cfg.timeoutSec, Catch::Matchers::WithinRel(2.5, 0.001));
        CHECK(cfg.policy == ConnectionPolicy::Direct);

        SampleNetworkConfig copy = cfg;
        SampleNetworkConfig moved = std::move(copy);
        CHECK(moved.host == "127.0.0.1");
        CHECK(moved.policy == ConnectionPolicy::Direct);
    }

    SECTION("Loads values from Configuration sub-path correctly")
    {
        Core::Config::Configuration config;
        config.set("network.host", "10.0.0.1");
        config.set("network.port", "9090");
        config.set("network.enabled", "false");
        config.set("network.timeout_sec", "5.0");
        config.set("network.policy", "failover");

        auto cfg = config.load<SampleNetworkConfig>("network");
        REQUIRE(cfg.has_value());

        CHECK(cfg->host == "10.0.0.1");
        CHECK(cfg->port == 9090);
        CHECK(cfg->enabled == false);
        CHECK_THAT(cfg->timeoutSec, Catch::Matchers::WithinRel(5.0, 0.001));
        CHECK(cfg->policy == ConnectionPolicy::Failover);
    }

    SECTION("Partial configuration retains defaults for missing keys")
    {
        Core::Config::Configuration config;
        config.set("network.port", "443");

        SampleNetworkConfig cfg;
        REQUIRE(config.loadInto(cfg, "network"));

        CHECK(cfg.host == "127.0.0.1");
        CHECK(cfg.port == 443);
        CHECK(cfg.enabled == true);
    }

    SECTION("Handles invalid type gracefully by returning false")
    {
        Core::Config::Configuration config;
        config.set("network.port", "not_an_integer");

        SampleNetworkConfig cfg;
        CHECK_FALSE(config.loadInto(cfg, "network"));
        CHECK(cfg.port == 8080);
    }

    SECTION("Handles invalid enum value gracefully by returning false")
    {
        Core::Config::Configuration config;
        config.set("network.policy", "unknown_policy");

        SampleNetworkConfig cfg;
        CHECK_FALSE(config.loadInto(cfg, "network"));
        CHECK(cfg.policy == ConnectionPolicy::Direct);
    }

    SECTION("Round-trips cleanly through Ir::Value")
    {
        Core::Config::Configuration config;
        config.set("network.host", "192.168.1.1");
        config.set("network.port", "3000");

        SampleNetworkConfig cfg;
        REQUIRE(config.loadInto(cfg, "network"));

        auto irVal = Core::Serialization::Ir::toIntermediate(cfg);
        REQUIRE(irVal.isObject());

        auto roundTripped = Core::Serialization::Ir::fromIntermediate<SampleNetworkConfig>(irVal);
        REQUIRE(roundTripped.has_value());
        CHECK(roundTripped->host == "192.168.1.1");
        CHECK(roundTripped->port == 3000);
        CHECK(roundTripped->enabled == true);
        CHECK(roundTripped->policy == ConnectionPolicy::Direct);
    }

    SECTION("Configuration::set() preserves sub-node focus")
    {
        Core::Config::Configuration root;
        root.set("network.host", "127.0.0.1");

        auto sub = root.get("network");
        REQUIRE(sub.has_value());
        sub->set("port", "9100");
        CHECK(sub->get<std::string>("host") == "127.0.0.1");
        CHECK(sub->get<int>("port") == 9100);
    }
}
