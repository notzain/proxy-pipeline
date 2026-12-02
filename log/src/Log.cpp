#include "log/Log.hpp"
#include "log/ConsoleLogSink.hpp"
#include "log/Structured.hpp"
#include <atomic>
#include <memory>
#include <mutex>

namespace {

std::mutex g_loggerMutex;
std::shared_ptr<Proxy::Log::ILogSink> g_currentSink;

/// Sentinel stored in g_cachedLevel until the active sink's level has been read once.
constexpr auto LevelUnknown = static_cast<std::uint8_t>(0xFF);

/// Lock-free mirror of the active sink's level, consulted by shouldLog() on hot paths.
std::atomic<std::uint8_t> g_cachedLevel { LevelUnknown };

/// Returns the active sink (creating default ConsoleLogSink if unset). Caller must hold g_loggerMutex.
std::shared_ptr<Proxy::Log::ILogSink> getActiveSinkLocked()
{
    if (!g_currentSink) {
        g_currentSink = std::make_shared<Proxy::Log::ConsoleLogSink>();
    }
    return g_currentSink;
}

/// Takes a thread-safe snapshot of the active sink so blocking sink I/O runs outside g_loggerMutex.
std::shared_ptr<Proxy::Log::ILogSink> snapshotActiveSink()
{
    std::lock_guard<std::mutex> lock(g_loggerMutex);
    return getActiveSinkLocked();
}

/// Refreshes the cached level from the active sink. Caller must hold g_loggerMutex.
void refreshCachedLevelLocked()
{
    g_cachedLevel.store(static_cast<std::uint8_t>(getActiveSinkLocked()->getLevel()), std::memory_order_relaxed);
}

} // namespace

namespace Proxy::Log {

void init(std::unique_ptr<ILogSink> sink)
{
    std::lock_guard<std::mutex> lock(g_loggerMutex);
    Level preservedLevel = g_currentSink ? g_currentSink->getLevel() : Level::Info;
    LogFormatOptions preservedOptions = g_currentSink ? g_currentSink->getFormatOptions() : LogFormatOptions { };
    std::shared_ptr<ILogSink> nextSink;
    if (sink) {
        nextSink = std::shared_ptr<ILogSink>(std::move(sink));
    } else {
        nextSink = std::make_shared<ConsoleLogSink>();
    }
    nextSink->setLevel(preservedLevel);
    nextSink->setFormatOptions(preservedOptions);
    g_currentSink = std::move(nextSink);
    refreshCachedLevelLocked();
}

void setLevel(Level level)
{
    std::lock_guard<std::mutex> lock(g_loggerMutex);
    getActiveSinkLocked()->setLevel(level);
    refreshCachedLevelLocked();
}

Level getLevel()
{
    std::lock_guard<std::mutex> lock(g_loggerMutex);
    return getActiveSinkLocked()->getLevel();
}

void setFormatOptions(const LogFormatOptions& options)
{
    std::lock_guard<std::mutex> lock(g_loggerMutex);
    getActiveSinkLocked()->setFormatOptions(options);
}

LogFormatOptions getFormatOptions()
{
    std::lock_guard<std::mutex> lock(g_loggerMutex);
    return getActiveSinkLocked()->getFormatOptions();
}

bool shouldLog(Level level) noexcept
{
    std::uint8_t cached = g_cachedLevel.load(std::memory_order_relaxed);
    if (cached == LevelUnknown) [[unlikely]] {
        std::lock_guard<std::mutex> lock(g_loggerMutex);
        refreshCachedLevelLocked();
        cached = g_cachedLevel.load(std::memory_order_relaxed);
    }
    return static_cast<std::uint8_t>(level) >= cached;
}

void flush()
{
    std::shared_ptr<ILogSink> sink;
    {
        std::lock_guard<std::mutex> lock(g_loggerMutex);
        sink = g_currentSink;
    }
    if (sink) {
        sink->flush();
    }
}

void log(Level level, std::string_view message)
{
    if (!shouldLog(level)) {
        return;
    }
    auto sink = snapshotActiveSink();
    sink->log(level, message);
}

void logStructured(const StructuredLogRecord& record)
{
    if (!shouldLog(record.level)) {
        return;
    }
    auto sink = snapshotActiveSink();
    sink->logStructured(record);
}

void trace(std::string_view message)
{
    log(Level::Trace, message);
}

void debug(std::string_view message)
{
    log(Level::Debug, message);
}

void info(std::string_view message)
{
    log(Level::Info, message);
}

void warn(std::string_view message)
{
    log(Level::Warn, message);
}

void error(std::string_view message)
{
    log(Level::Error, message);
}

void critical(std::string_view message)
{
    log(Level::Critical, message);
}

} // namespace Proxy::Log
