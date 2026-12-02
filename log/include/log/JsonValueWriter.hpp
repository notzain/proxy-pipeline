#pragma once

#include "log/Structured.hpp"
#include <cmath>
#include <fmt/format.h>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>

namespace Proxy::Log {

/**
 * @brief Customization point for structured JSON field reflection in Proxy::Log.
 *
 * Higher layers (such as Core::Serialization) may specialize this trait to expose
 * `static constexpr auto fields()` without introducing a reverse dependency from
 * `log/` to `core/`.
 */
template <typename T, typename Enable = void>
struct FieldTraits { };

} // namespace Proxy::Log

namespace Proxy::Log::Detail {

template <typename T, typename = void>
struct HasCustomFields : std::false_type { };

template <typename T>
struct HasCustomFields<T, std::void_t<decltype(T::fields())>> : std::true_type { };

template <typename T, typename = void>
struct HasFieldTraits : std::false_type { };

template <typename T>
struct HasFieldTraits<T, std::void_t<decltype(::Proxy::Log::FieldTraits<T>::fields())>> : std::true_type { };

template <typename T>
inline constexpr bool IsReflectedEntity = HasCustomFields<std::decay_t<T>>::value || HasFieldTraits<std::decay_t<T>>::value;

template <typename OutputIt, typename T>
void writeJsonValue(OutputIt& out, const T& val);

template <typename OutputIt, typename StructT, typename FieldsTuple>
void writeJsonStruct(OutputIt& out, const StructT& val, const FieldsTuple& fields)
{
    *out++ = '{';
    bool first = true;
    std::apply([&](const auto&... fieldDescs) {
        ([&](const auto& desc) {
            if (!first) {
                *out++ = ',';
            }
            first = false;
            *out++ = '"';
            for (char c : desc.name) {
                *out++ = c;
            }
            *out++ = '"';
            *out++ = ':';
            writeJsonValue(out, val.*(desc.memberPtr));
        }(fieldDescs),
            ...);
    },
        fields);
    *out++ = '}';
}

template <typename OutputIt>
inline void writeEscapedJsonString(OutputIt& out, std::string_view sv)
{
    *out++ = '"';
    for (unsigned char c : sv) {
        switch (c) {
        case '"':
            *out++ = '\\';
            *out++ = '"';
            break;
        case '\\':
            *out++ = '\\';
            *out++ = '\\';
            break;
        case '\b':
            *out++ = '\\';
            *out++ = 'b';
            break;
        case '\f':
            *out++ = '\\';
            *out++ = 'f';
            break;
        case '\n':
            *out++ = '\\';
            *out++ = 'n';
            break;
        case '\r':
            *out++ = '\\';
            *out++ = 'r';
            break;
        case '\t':
            *out++ = '\\';
            *out++ = 't';
            break;
        default:
            if (c < 0x20) {
                out = fmt::format_to(out, "\\u{:04x}", static_cast<unsigned int>(c));
            } else {
                *out++ = static_cast<char>(c);
            }
            break;
        }
    }
    *out++ = '"';
}

template <typename OutputIt, typename T>
void writeJsonValue(OutputIt& out, const T& val)
{
    using CleanT = std::decay_t<T>;

    if constexpr (std::is_same_v<CleanT, bool>) {
        if (val) {
            out = fmt::format_to(out, "true");
        } else {
            out = fmt::format_to(out, "false");
        }
    } else if constexpr (std::is_floating_point_v<CleanT>) {
        if (std::isfinite(val)) {
            out = fmt::format_to(out, "{}", val);
        } else {
            out = fmt::format_to(out, "null");
        }
    } else if constexpr (std::is_integral_v<CleanT>) {
        out = fmt::format_to(out, "{}", val);
    } else if constexpr (std::is_same_v<CleanT, const char*>) {
        if (val == nullptr) {
            out = fmt::format_to(out, "null");
        } else {
            writeEscapedJsonString(out, std::string_view(val));
        }
    } else if constexpr (std::is_same_v<CleanT, std::string> || std::is_same_v<CleanT, std::string_view>) {
        writeEscapedJsonString(out, std::string_view(val));
    } else if constexpr (HasCustomFields<CleanT>::value) {
        writeJsonStruct(out, val, CleanT::fields());
    } else if constexpr (HasFieldTraits<CleanT>::value) {
        writeJsonStruct(out, val, ::Proxy::Log::FieldTraits<CleanT>::fields());
    } else {
        writeEscapedJsonString(out, fmt::format("{}", val));
    }
}

template <typename T>
std::string serializeReflectedToJson(const T& val)
{
    using CleanT = std::decay_t<T>;
    fmt::memory_buffer buf;
    auto out = std::back_inserter(buf);
    if constexpr (HasCustomFields<CleanT>::value) {
        writeJsonStruct(out, val, CleanT::fields());
    } else if constexpr (HasFieldTraits<CleanT>::value) {
        writeJsonStruct(out, val, ::Proxy::Log::FieldTraits<CleanT>::fields());
    } else {
        writeJsonValue(out, val);
    }
    return std::string(buf.data(), buf.size());
}

} // namespace Proxy::Log::Detail
