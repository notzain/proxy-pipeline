#pragma once

#include "log/ILogSink.hpp"
#include "log/Structured.hpp"
#include <fmt/format.h>
#include <iterator>
#include <spdlog/spdlog.h>
#include <string_view>
#include <type_traits>
#include <variant>

namespace Proxy::Log::Detail {

inline spdlog::level::level_enum toSpdlogLevel(Proxy::Log::Level level) noexcept
{
    switch (level) {
    case Proxy::Log::Level::Trace:
        return spdlog::level::trace;
    case Proxy::Log::Level::Debug:
        return spdlog::level::debug;
    case Proxy::Log::Level::Info:
        return spdlog::level::info;
    case Proxy::Log::Level::Warn:
        return spdlog::level::warn;
    case Proxy::Log::Level::Error:
        return spdlog::level::err;
    case Proxy::Log::Level::Critical:
        return spdlog::level::critical;
    case Proxy::Log::Level::Off:
        return spdlog::level::off;
    }
    return spdlog::level::info;
}

inline Proxy::Log::Level fromSpdlogLevel(spdlog::level::level_enum level) noexcept
{
    switch (level) {
    case spdlog::level::trace:
        return Proxy::Log::Level::Trace;
    case spdlog::level::debug:
        return Proxy::Log::Level::Debug;
    case spdlog::level::info:
        return Proxy::Log::Level::Info;
    case spdlog::level::warn:
        return Proxy::Log::Level::Warn;
    case spdlog::level::err:
        return Proxy::Log::Level::Error;
    case spdlog::level::critical:
        return Proxy::Log::Level::Critical;
    case spdlog::level::off:
        return Proxy::Log::Level::Off;
    default:
        return Proxy::Log::Level::Info;
    }
}

inline void applyDefaultSpdlogPattern(spdlog::logger& logger)
{
    logger.set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] %v");
}

[[nodiscard]] inline std::string_view extractFilename(std::string_view path) noexcept
{
    const auto pos = path.find_last_of("/\\");
    return (pos == std::string_view::npos) ? path : path.substr(pos + 1);
}

[[nodiscard]] inline std::string_view formatFilename(std::string_view path, LogFilenameMode mode) noexcept
{
    if (mode == LogFilenameMode::None || path.empty()) {
        return { };
    }
    const auto filename = extractFilename(path);
    if (mode == LogFilenameMode::Stem) {
        const auto dot = filename.find_last_of('.');
        return (dot == std::string_view::npos) ? filename : filename.substr(0, dot);
    }
    return filename;
}

inline void formatStructuredText(
    fmt::memory_buffer& buf,
    const StructuredLogRecord& record,
    const LogFormatOptions& opts)
{
    const auto formattedFile = formatFilename(record.file, opts.filename);
    const bool hasFile = !formattedFile.empty();
    const bool hasLine = opts.includeLine && record.line > 0;
    const bool hasCol = opts.includeColumn && record.column > 0;
    const bool hasFunc = opts.includeFunction && !record.function.empty();

    if (hasFile || hasLine || hasCol || hasFunc) {
        buf.push_back('[');
        bool needSpace = false;
        if (hasFile) {
            buf.append(formattedFile);
            needSpace = true;
        }
        if (hasLine) {
            fmt::format_to(std::back_inserter(buf), "{}{}", hasFile ? ":" : "L", record.line);
            needSpace = true;
        }
        if (hasCol) {
            fmt::format_to(std::back_inserter(buf), "{}{}", (hasFile || hasLine) ? ":" : "C", record.column);
            needSpace = true;
        }
        if (hasFunc) {
            if (needSpace) {
                buf.push_back(' ');
            }
            buf.append(record.function);
        }
        buf.push_back(']');
        buf.push_back(' ');
    }

    buf.append(record.message);

    if (record.fields && record.fieldCount > record.trailingFieldStart) {
        buf.push_back(' ');
        buf.push_back('[');
        for (size_t i = record.trailingFieldStart; i < record.fieldCount; ++i) {
            const auto& field = record.fields[i];
            if (i > record.trailingFieldStart) {
                buf.push_back(' ');
            }
            fmt::format_to(std::back_inserter(buf), "{}=", field.key());
            std::visit([&buf](const auto& val) {
                using T = std::decay_t<decltype(val)>;
                if constexpr (std::is_same_v<T, std::monostate>) {
                    buf.append(std::string_view("null"));
                } else if constexpr (std::is_same_v<T, bool>) {
                    buf.append(val ? std::string_view("true") : std::string_view("false"));
                } else if constexpr (std::is_arithmetic_v<T>) {
                    fmt::format_to(std::back_inserter(buf), "{}", val);
                } else if constexpr (std::is_same_v<T, std::string_view> || std::is_same_v<T, std::string>) {
                    buf.append(val);
                }
            },
                field.value());
        }
        buf.push_back(']');
    }
}

} // namespace Proxy::Log::Detail
