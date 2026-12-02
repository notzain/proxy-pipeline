#pragma once

#include "core/serialization/ir/Value.hpp"
#include <charconv>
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

    if (!text.empty()) {
        std::int64_t ival = 0;
        const auto [intPtr, intEc] = std::from_chars(text.data(), text.data() + text.size(), ival);
        if (intEc == std::errc() && intPtr == text.data() + text.size()) {
            val.raw() = ival;
            return val;
        }

        // Null-terminate safely before calling std::strtod (text is a non-NUL string_view).
        char stackBuf[64];
        std::string heapBuf;
        const char* cstr = nullptr;
        if (text.size() < sizeof(stackBuf)) {
            std::copy(text.begin(), text.end(), stackBuf);
            stackBuf[text.size()] = '\0';
            cstr = stackBuf;
        } else {
            heapBuf.assign(text);
            cstr = heapBuf.c_str();
        }

        char* endPtr = nullptr;
        const double dval = std::strtod(cstr, &endPtr);
        if (endPtr == cstr + text.size()) {
            val.raw() = dval;
            return val;
        }
    }

    if (inPlace) {
        val.raw() = text;
    } else {
        val.raw() = std::string(text);
    }
    return val;
}

} // namespace Core::Serialization::Xml::Detail
