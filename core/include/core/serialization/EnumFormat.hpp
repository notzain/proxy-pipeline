#pragma once

#include "core/serialization/TypeTraits.hpp"
#include <fmt/format.h>
#include <string_view>
#include <type_traits>

template <typename T>
struct fmt::formatter<T, char, std::enable_if_t<Core::Serialization::ReflectedEnum<T>>> : fmt::formatter<std::string_view> {
    auto format(T value, fmt::format_context& ctx) const
    {
        if (auto str = Core::Serialization::toString(value)) {
            return fmt::formatter<std::string_view>::format(*str, ctx);
        }
        return fmt::format_to(ctx.out(), "{}", static_cast<std::underlying_type_t<T>>(value));
    }
};
