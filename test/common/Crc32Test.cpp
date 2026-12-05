#include "common/hash/Crc32.hpp"
#include <catch2/catch_test_macros.hpp>
#include <string_view>

TEST_CASE("Common::Hash::crc32 matches standard IEEE 802.3 test vectors", "[common][hash][crc32]")
{
    REQUIRE(Common::Hash::crc32(std::string_view { "" }) == 0x00000000u);
    REQUIRE(Common::Hash::crc32(std::string_view { "123456789" }) == 0xCBF43926u);

    // Incremental/streaming update via seed must match one-shot CRC32.
    const std::uint32_t part1 = Common::Hash::crc32(std::string_view { "1234" });
    const std::uint32_t full = Common::Hash::crc32(std::string_view { "56789" }, part1);
    REQUIRE(full == 0xCBF43926u);
}
