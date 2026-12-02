#pragma once

#include "core/serialization/TypeTraits.hpp"
#include <array>

namespace Core::Net::Framing {

/**
 * @brief Byte order for length-prefixed stream framing headers.
 */
enum class Endianness {
    Big,
    Little
};

} // namespace Core::Net::Framing

namespace Core::Serialization {

template <>
struct EnumTraits<Core::Net::Framing::Endianness> {
    static constexpr auto entries()
    {
        return std::array {
            Core::Serialization::enumEntry("big", Core::Net::Framing::Endianness::Big),
            Core::Serialization::enumEntry("little", Core::Net::Framing::Endianness::Little)
        };
    }
};

} // namespace Core::Serialization
