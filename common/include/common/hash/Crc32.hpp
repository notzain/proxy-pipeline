#pragma once

#include "common/compat/Span.hpp"
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace Common::Hash {

/**
 * @brief Computes an IEEE 802.3 CRC32 checksum (polynomial `0xEDB88320`, matching `zlib.crc32`).
 *
 * Uses ARM64 hardware CRC instructions (`__crc32d`/`__crc32w`/`__crc32b`) when available and
 * a portable slicing-by-8 table implementation elsewhere (x86_64 Linux, Windows, macOS, RISC-V).
 * Both paths produce bit-for-bit identical output.
 *
 * @param data Byte span to checksum.
 * @param seed Optional previous CRC32 value for incremental/streaming updates (default `0`).
 * @return 32-bit IEEE CRC32 checksum.
 */
[[nodiscard]] std::uint32_t crc32(
    Common::Compat::span<const std::byte> data,
    std::uint32_t seed = 0) noexcept;

/**
 * @brief Convenience overload computing IEEE 802.3 CRC32 over a character string view.
 */
[[nodiscard]] std::uint32_t crc32(std::string_view data, std::uint32_t seed = 0) noexcept;

} // namespace Common::Hash
