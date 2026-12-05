#include "common/hash/Crc32.hpp"
#include <array>
#include <cstring>
#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif

namespace Common::Hash {

namespace {

#if !defined(__ARM_FEATURE_CRC32)
    constexpr std::array<std::array<std::uint32_t, 256>, 8> makeCrc32Tables() noexcept
    {
        std::array<std::array<std::uint32_t, 256>, 8> tables { };
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int bit = 0; bit < 8; ++bit) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            tables[0][i] = c;
        }
        for (std::size_t t = 1; t < 8; ++t) {
            for (std::uint32_t i = 0; i < 256; ++i) {
                const std::uint32_t prev = tables[t - 1][i];
                tables[t][i] = (prev >> 8) ^ tables[0][prev & 0xFFu];
            }
        }
        return tables;
    }

    constexpr std::array<std::array<std::uint32_t, 256>, 8> kCrc32Tables = makeCrc32Tables();

    std::uint32_t decodeU32LE(const std::byte* src) noexcept
    {
        return static_cast<std::uint32_t>(src[0])
            | (static_cast<std::uint32_t>(src[1]) << 8)
            | (static_cast<std::uint32_t>(src[2]) << 16)
            | (static_cast<std::uint32_t>(src[3]) << 24);
    }
#endif

} // namespace

std::uint32_t crc32(Common::Compat::span<const std::byte> data, std::uint32_t seed) noexcept
{
    std::uint32_t crc = ~seed;
    const std::byte* ptr = data.data();
    std::size_t len = data.size();

#if defined(__ARM_FEATURE_CRC32)
    while (len >= 8) {
        std::uint64_t chunk = 0;
        std::memcpy(&chunk, ptr, sizeof(chunk));
        crc = __crc32d(crc, chunk);
        ptr += 8;
        len -= 8;
    }
    if (len >= 4) {
        std::uint32_t chunk = 0;
        std::memcpy(&chunk, ptr, sizeof(chunk));
        crc = __crc32w(crc, chunk);
        ptr += 4;
        len -= 4;
    }
    while (len > 0) {
        crc = __crc32b(crc, static_cast<std::uint8_t>(*ptr++));
        --len;
    }
#else
    while (len >= 8) {
        const std::uint32_t lo = decodeU32LE(ptr) ^ crc;
        const std::uint32_t hi = decodeU32LE(ptr + 4);
        crc = kCrc32Tables[7][lo & 0xFFu]
            ^ kCrc32Tables[6][(lo >> 8) & 0xFFu]
            ^ kCrc32Tables[5][(lo >> 16) & 0xFFu]
            ^ kCrc32Tables[4][lo >> 24]
            ^ kCrc32Tables[3][hi & 0xFFu]
            ^ kCrc32Tables[2][(hi >> 8) & 0xFFu]
            ^ kCrc32Tables[1][(hi >> 16) & 0xFFu]
            ^ kCrc32Tables[0][hi >> 24];
        ptr += 8;
        len -= 8;
    }
    while (len > 0) {
        const auto idx = static_cast<std::uint8_t>((crc ^ static_cast<std::uint8_t>(*ptr++)) & 0xFFu);
        crc = kCrc32Tables[0][idx] ^ (crc >> 8);
        --len;
    }
#endif

    return ~crc;
}

std::uint32_t crc32(std::string_view data, std::uint32_t seed) noexcept
{
    return crc32(
        Common::Compat::span<const std::byte>(reinterpret_cast<const std::byte*>(data.data()), data.size()),
        seed);
}

} // namespace Common::Hash
