#pragma once

#include "core/serialization/ir/Value.hpp"
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

namespace Core::Serialization::Xml::Detail {

/**
 * @brief Trims leading and trailing ASCII whitespace from a string view.
 */
inline std::string_view trimWhitespace(std::string_view text) noexcept
{
    const auto start = text.find_first_not_of(" \t\r\n");
    if (start == std::string_view::npos) {
        return { };
    }
    const auto end = text.find_last_not_of(" \t\r\n");
    return text.substr(start, end - start + 1);
}

/**
 * @brief Parses an XML text/attribute scalar into a typed Ir::Value.
 *
 * Infers bool, int64, double, or falls back to string/string_view.
 */
inline Ir::Value parseScalarValue(std::string_view text, bool inPlace)
{
    Ir::Value val;
    if (text == "true") {
        val.raw() = true;
        return val;
    }
    if (text == "false") {
        val.raw() = false;
        return val;
    }

    char* endPtr = nullptr;
    const long long ival = std::strtoll(text.data(), &endPtr, 10);
    if (endPtr == text.data() + text.size()) {
        val.raw() = static_cast<std::int64_t>(ival);
        return val;
    }

    const double dval = std::strtod(text.data(), &endPtr);
    if (endPtr == text.data() + text.size()) {
        val.raw() = dval;
        return val;
    }

    if (inPlace) {
        val.raw() = text;
    } else {
        val.raw() = std::string(text);
    }
    return val;
}

} // namespace Core::Serialization::Xml::Detail
