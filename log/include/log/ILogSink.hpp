#pragma once

#include <cstdint>
#include <string_view>

namespace Proxy::Log {

/**
 * @brief Severity level for log messages.
 */
enum class Level : std::uint8_t {
    Trace,
    Debug,
    Info,
    Warn,
    Error,
    Critical,
    Off
};

/**
 * @brief Controls how source filenames are rendered in log output.
 */
enum class LogFilenameMode : std::uint8_t {
    None, ///< Omit filename completely.
    Stem, ///< Emit filename without extension (e.g. `UdsInputChannel`).
    Full ///< Emit filename with extension (e.g. `UdsInputChannel.cpp`).
};

/**
 * @brief Controls optional source-location metadata fields emitted by a sink.
 */
struct LogFormatOptions {
    LogFilenameMode filename { LogFilenameMode::Full };
    bool includeFunction { false };
    bool includeLine { true };
    bool includeColumn { false };
};

/**
 * @brief Abstract interface representing a logging sink destination.
 */
class ILogSink {
public:
    virtual ~ILogSink() = default;

    /**
     * @brief Emits a log message with the specified severity level.
     *
     * @param level Severity level of the log message.
     * @param message Pre-formatted message string view.
     */
    virtual void log(Level level, std::string_view message) = 0;

    /**
     * @brief Emits a structured log record with key-value fields and optional source location.
     *
     * Default implementation delegates to log(level, message) for backward compatibility.
     *
     * @param record Structured log event description.
     */
    virtual void logStructured(const struct StructuredLogRecord& record);

    /**
     * @brief Flushes buffered log messages to the underlying destination.
     */
    virtual void flush() = 0;

    /**
     * @brief Sets the logging severity threshold for this sink.
     *
     * @param level Minimum severity level required for messages to be logged.
     */
    virtual void setLevel(Level level) = 0;

    /**
     * @brief Gets the current logging severity threshold of this sink.
     *
     * @return Level Current severity level.
     */
    [[nodiscard]] virtual Level getLevel() const = 0;

    /**
     * @brief Configures optional source-location metadata fields emitted by this sink.
     */
    virtual void setFormatOptions(const LogFormatOptions& options);

    /**
     * @brief Returns the active formatting options configured on this sink.
     */
    [[nodiscard]] virtual LogFormatOptions getFormatOptions() const;

protected:
    LogFormatOptions m_formatOptions { };
};

} // namespace Proxy::Log
