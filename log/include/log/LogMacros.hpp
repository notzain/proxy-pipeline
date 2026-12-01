#pragma once

#include "log/ComponentTag.hpp"
#include "log/JsonValueWriter.hpp"
#include "log/Structured.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fmt/format.h>
#include <string_view>
#include <type_traits>
#include <utility>

#ifndef PROXY_LOG_TAG
#define PROXY_LOG_CURRENT_COMPONENT ::Proxy::Log::Detail::extractStem(__FILE__)
#else
#define PROXY_LOG_CURRENT_COMPONENT std::string_view(PROXY_LOG_TAG)
#endif

namespace Proxy::Log {
bool shouldLog(Level level) noexcept;
void logStructured(const StructuredLogRecord& record);
}

namespace Proxy::Log::Detail {

template <size_t N>
struct StaticString {
    char data[N] { };
    static constexpr size_t size = N;

    constexpr StaticString(const char (&str)[N]) noexcept
    {
        for (size_t i = 0; i < N; ++i) {
            data[i] = str[i];
        }
    }

    [[nodiscard]] constexpr size_t countNamedPlaceholders() const noexcept
    {
        size_t count = 0;
        for (size_t i = 0; i + 1 < N; ++i) {
            if (data[i] == '{') {
                if (data[i + 1] == '{') {
                    ++i;
                    continue;
                }
                if (data[i + 1] == '}') {
                    // Anonymous {} placeholder
                } else {
                    ++count;
                }
            }
        }
        return count;
    }

    [[nodiscard]] constexpr size_t countTotalPlaceholders() const noexcept
    {
        size_t count = 0;
        for (size_t i = 0; i + 1 < N; ++i) {
            if (data[i] == '{') {
                if (data[i + 1] == '{') {
                    ++i;
                    continue;
                }
                ++count;
            }
        }
        return count;
    }

    [[nodiscard]] constexpr std::string_view getPlaceholderName(size_t targetIdx) const noexcept
    {
        size_t currentIdx = 0;
        for (size_t i = 0; i + 1 < N; ++i) {
            if (data[i] == '{') {
                if (data[i + 1] == '{') {
                    ++i;
                    continue;
                }
                if (data[i + 1] == '}') {
                    if (currentIdx == targetIdx) {
                        return "";
                    }
                    ++currentIdx;
                    ++i;
                    continue;
                }
                const size_t start = i + 1;
                size_t end = start;
                while (end < N && data[end] != '}' && data[end] != ':') {
                    ++end;
                }
                if (currentIdx == targetIdx) {
                    return std::string_view(&data[start], end - start);
                }
                ++currentIdx;
                while (end < N && data[end] != '}') {
                    ++end;
                }
                i = end;
            }
        }
        return "";
    }

    [[nodiscard]] constexpr std::array<char, N> toAnonymous() const noexcept
    {
        std::array<char, N> result { };
        size_t w = 0;
        for (size_t r = 0; r < N && data[r] != '\0'; ++r) {
            if (data[r] == '{') {
                if (data[r + 1] == '{') {
                    result[w++] = '{';
                    result[w++] = '{';
                    ++r;
                    continue;
                }
                result[w++] = '{';
                size_t p = r + 1;
                while (p < N && data[p] != '\0' && data[p] != '}' && data[p] != ':') {
                    ++p;
                }
                if (p < N && data[p] == ':') {
                    while (p < N && data[p] != '\0' && data[p] != '}') {
                        result[w++] = data[p++];
                    }
                }
                result[w++] = '}';
                r = p;
            } else {
                result[w++] = data[r];
            }
        }
        result[w] = '\0';
        return result;
    }
};

template <typename T, typename = void>
struct FieldBuilder {
    static LogField build(std::string_view key, const T& val)
    {
        using CleanT = std::decay_t<T>;
        if constexpr (std::is_same_v<CleanT, LogField>) {
            return val;
        } else if constexpr (IsReflectedEntity<CleanT>) {
            return LogField::rawJson(key, serializeReflectedToJson(val));
        } else if constexpr (std::is_constructible_v<LogField, std::string_view, T>) {
            return LogField(key, val);
        } else {
            return LogField(key, fmt::format("{}", val));
        }
    }
};

template <typename T>
LogField makeField(std::string_view key, const T& val)
{
    return FieldBuilder<std::decay_t<T>>::build(key, val);
}

template <size_t N>
std::array<std::string_view, N> parseVariableNames(std::string_view str)
{
    std::array<std::string_view, N> result { };
    size_t start = 0;
    size_t arrIdx = 0;
    while (start < str.size() && arrIdx < N) {
        while (start < str.size() && (str[start] == ' ' || str[start] == ',')) {
            ++start;
        }
        size_t end = start;
        int parens = 0;
        int braces = 0;
        while (end < str.size()) {
            if (str[end] == '(') {
                ++parens;
            } else if (str[end] == ')') {
                if (parens > 0) {
                    --parens;
                }
            } else if (str[end] == '{') {
                ++braces;
            } else if (str[end] == '}') {
                if (braces > 0) {
                    --braces;
                }
            } else if (str[end] == ',' && parens == 0 && braces == 0) {
                break;
            }
            ++end;
        }
        size_t trimEnd = end;
        while (trimEnd > start && str[trimEnd - 1] == ' ') {
            --trimEnd;
        }
        if (start < trimEnd) {
            result[arrIdx++] = str.substr(start, trimEnd - start);
        }
        start = end + 1;
    }
    return result;
}

struct SourceLocation {
    std::string_view file { "" };
    std::string_view function { "" };
    std::uint32_t line { 0 };
    std::uint32_t column { 0 };
};

template <size_t FormatArgCount, typename... Args>
void logHybrid(Level level, std::string_view component, const SourceLocation& loc, std::string_view fmtPattern,
    const std::array<std::string_view, sizeof...(Args)>& names, const Args&... args)
{
    if (!::Proxy::Log::shouldLog(level)) {
        return;
    }

    std::tuple<const Args&...> argsTuple(args...);
    std::string formattedMsg;

    if constexpr (FormatArgCount == 0) {
        formattedMsg = std::string(fmtPattern);
    } else {
        auto formatWithTuple = [&]<size_t... Is>(std::index_sequence<Is...>) {
            return fmt::vformat(fmtPattern, fmt::make_format_args(std::get<Is>(argsTuple)...));
        };
        formattedMsg = formatWithTuple(std::make_index_sequence<FormatArgCount> { });
    }

    size_t idx = 0;
    std::array<LogField, sizeof...(Args)> fields { };
    (([&]() {
        fields[idx] = makeField(names[idx], args);
        ++idx;
    }()),
        ...);

    StructuredLogRecord record;
    record.level = level;
    record.component = component;
    record.message = formattedMsg;
    record.fields = fields.data();
    record.fieldCount = sizeof...(Args);
    record.trailingFieldStart = FormatArgCount;
    record.isInterpolated = (FormatArgCount > 0);
    record.file = loc.file;
    record.function = loc.function;
    record.line = loc.line;
    record.column = loc.column;

    ::Proxy::Log::logStructured(record);
}

template <typename... Args>
void logPlain(Level level, std::string_view component, const SourceLocation& loc, std::string_view message,
    std::string_view varNamesStr, const Args&... args)
{
    constexpr size_t count = sizeof...(Args);
    std::array<std::string_view, count> names = parseVariableNames<count>(varNamesStr);
    logHybrid<0>(level, component, loc, message, names, args...);
}

inline void logSimple(Level level, std::string_view component, const SourceLocation& loc, std::string_view message)
{
    if (!::Proxy::Log::shouldLog(level)) {
        return;
    }
    StructuredLogRecord record;
    record.level = level;
    record.component = component;
    record.message = message;
    record.fields = nullptr;
    record.fieldCount = 0;
    record.trailingFieldStart = 0;
    record.isInterpolated = false;
    record.file = loc.file;
    record.function = loc.function;
    record.line = loc.line;
    record.column = loc.column;
    ::Proxy::Log::logStructured(record);
}

constexpr std::string_view extractArgNames(std::string_view allArgsStr) noexcept
{
    size_t i = 0;
    while (i < allArgsStr.size() && allArgsStr[i] == ' ') {
        ++i;
    }
    if (i < allArgsStr.size() && allArgsStr[i] == '"') {
        ++i;
        while (i < allArgsStr.size()) {
            if (allArgsStr[i] == '\\' && i + 1 < allArgsStr.size()) {
                i += 2;
            } else if (allArgsStr[i] == '"') {
                ++i;
                break;
            } else {
                ++i;
            }
        }
    }
    while (i < allArgsStr.size() && (allArgsStr[i] == ' ' || allArgsStr[i] == ',')) {
        ++i;
    }
    if (i >= allArgsStr.size()) {
        return { };
    }
    return allArgsStr.substr(i);
}

template <const auto& RawFmt, typename... Args>
void dispatchLog(Level level, std::string_view component, const SourceLocation& loc, std::string_view allArgsStr, const Args&... args)
{
    if constexpr (sizeof...(Args) == 0) {
        logSimple(level, component, loc, std::string_view(RawFmt.data));
    } else {
        constexpr size_t namedCount = RawFmt.countNamedPlaceholders();
        constexpr size_t totalCount = RawFmt.countTotalPlaceholders();
        constexpr size_t totalArgs = sizeof...(Args);
        std::string_view varNamesStr = extractArgNames(allArgsStr);

        if constexpr (namedCount > 0 && namedCount <= totalArgs) {
            // Case 1: Format string has {named} placeholders (and optionally trailing context args)
            static constexpr auto anonChars = RawFmt.toAnonymous();
            std::array<std::string_view, totalArgs> exprNames = parseVariableNames<totalArgs>(varNamesStr);
            std::array<std::string_view, totalArgs> finalNames;
            for (size_t i = 0; i < namedCount; ++i) {
                finalNames[i] = RawFmt.getPlaceholderName(i);
            }
            for (size_t i = namedCount; i < totalArgs; ++i) {
                finalNames[i] = exprNames[i];
            }
            logHybrid<namedCount>(level, component, loc, std::string_view(anonChars.data()), finalNames, args...);
        } else if constexpr (totalCount > 0 && totalCount <= totalArgs) {
            // Case 2: Format string has anonymous {} placeholders (and optionally trailing context args)
            std::array<std::string_view, totalArgs> exprNames = parseVariableNames<totalArgs>(varNamesStr);
            logHybrid<totalCount>(level, component, loc, std::string_view(RawFmt.data), exprNames, args...);
        } else {
            // Case 3: Plain message without placeholders; all trailing arguments become fields
            logPlain(level, component, loc, std::string_view(RawFmt.data), varNamesStr, args...);
        }
    }
}

template <typename Rep, typename Period>
[[nodiscard]] inline bool shouldLogEvery(
    std::atomic<std::int64_t>& lastLogNs,
    std::chrono::duration<Rep, Period> interval) noexcept
{
    const auto intervalNs = std::chrono::duration_cast<std::chrono::nanoseconds>(interval).count();
    if (intervalNs <= 0) {
        return true;
    }

    const auto nowNs = std::max<std::int64_t>(
        1,
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());

    auto prev = lastLogNs.load(std::memory_order_relaxed);
    while (prev == 0 || (nowNs - prev) >= intervalNs) {
        if (lastLogNs.compare_exchange_weak(
                prev, nowNs, std::memory_order_relaxed, std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

} // namespace Proxy::Log::Detail

#if defined(__has_builtin)
#if __has_builtin(__builtin_COLUMN)
#define PROXY_LOG_CURRENT_COLUMN() static_cast<::std::uint32_t>(__builtin_COLUMN())
#else
#define PROXY_LOG_CURRENT_COLUMN() ::std::uint32_t(0)
#endif
#else
#define PROXY_LOG_CURRENT_COLUMN() ::std::uint32_t(0)
#endif

#define PROXY_LOG_CURRENT_LOC()                                                                \
    ::Proxy::Log::Detail::SourceLocation                                                       \
    {                                                                                          \
        __FILE__, __func__, static_cast<::std::uint32_t>(__LINE__), PROXY_LOG_CURRENT_COLUMN() \
    }

#define PROXY_LOG_EXPAND(level, fmtStr, ...)                                      \
    do {                                                                          \
        if (::Proxy::Log::shouldLog(level)) {                                     \
            static constexpr ::Proxy::Log::Detail::StaticString s_rawFmt(fmtStr); \
            ::Proxy::Log::Detail::dispatchLog<s_rawFmt>(                          \
                level, PROXY_LOG_CURRENT_COMPONENT, PROXY_LOG_CURRENT_LOC(),      \
                #__VA_ARGS__, ##__VA_ARGS__);                                     \
        }                                                                         \
    } while (0)

#define PROXY_LOG_EXPAND_EVERY(level, interval, fmtStr, ...)                          \
    do {                                                                              \
        if (::Proxy::Log::shouldLog(level)) {                                         \
            static ::std::atomic<::std::int64_t> s_lastLogNs { 0 };                   \
            if (::Proxy::Log::Detail::shouldLogEvery(s_lastLogNs, (interval))) {      \
                static constexpr ::Proxy::Log::Detail::StaticString s_rawFmt(fmtStr); \
                ::Proxy::Log::Detail::dispatchLog<s_rawFmt>(                          \
                    level, PROXY_LOG_CURRENT_COMPONENT, PROXY_LOG_CURRENT_LOC(),      \
                    #__VA_ARGS__, ##__VA_ARGS__);                                     \
            }                                                                         \
        }                                                                             \
    } while (0)

#define PROXY_LOG_TRACE(...) PROXY_LOG_EXPAND(::Proxy::Log::Level::Trace, __VA_ARGS__)
#define PROXY_LOG_DEBUG(...) PROXY_LOG_EXPAND(::Proxy::Log::Level::Debug, __VA_ARGS__)
#define PROXY_LOG_INFO(...) PROXY_LOG_EXPAND(::Proxy::Log::Level::Info, __VA_ARGS__)
#define PROXY_LOG_WARN(...) PROXY_LOG_EXPAND(::Proxy::Log::Level::Warn, __VA_ARGS__)
#define PROXY_LOG_ERROR(...) PROXY_LOG_EXPAND(::Proxy::Log::Level::Error, __VA_ARGS__)
#define PROXY_LOG_CRITICAL(...) PROXY_LOG_EXPAND(::Proxy::Log::Level::Critical, __VA_ARGS__)

#define PROXY_LOG_TRACE_EVERY(interval, ...) PROXY_LOG_EXPAND_EVERY(::Proxy::Log::Level::Trace, interval, __VA_ARGS__)
#define PROXY_LOG_DEBUG_EVERY(interval, ...) PROXY_LOG_EXPAND_EVERY(::Proxy::Log::Level::Debug, interval, __VA_ARGS__)
#define PROXY_LOG_INFO_EVERY(interval, ...) PROXY_LOG_EXPAND_EVERY(::Proxy::Log::Level::Info, interval, __VA_ARGS__)
#define PROXY_LOG_WARN_EVERY(interval, ...) PROXY_LOG_EXPAND_EVERY(::Proxy::Log::Level::Warn, interval, __VA_ARGS__)
#define PROXY_LOG_ERROR_EVERY(interval, ...) PROXY_LOG_EXPAND_EVERY(::Proxy::Log::Level::Error, interval, __VA_ARGS__)
#define PROXY_LOG_CRITICAL_EVERY(interval, ...) PROXY_LOG_EXPAND_EVERY(::Proxy::Log::Level::Critical, interval, __VA_ARGS__)
