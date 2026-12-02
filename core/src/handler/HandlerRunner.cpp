#include "core/handler/HandlerRunner.hpp"
#include "backend/IBackend.hpp"
#include "core/handler/PosixSignalManager.hpp"
#include "core/telemetry/StatsDExporter.hpp"
#include "core/threading/DedicatedThreadStrategy.hpp"
#include "core/threading/SequentialStrategy.hpp"
#include "core/threading/ThreadPoolStrategy.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <utility>

namespace Core::Handler {

namespace {

    std::optional<Proxy::Log::Level> parseLogLevel(std::string_view levelStr)
    {
        std::string lower;
        lower.reserve(levelStr.size());
        for (char c : levelStr) {
            lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        if (lower == "trace") {
            return Proxy::Log::Level::Trace;
        }
        if (lower == "debug") {
            return Proxy::Log::Level::Debug;
        }
        if (lower == "info") {
            return Proxy::Log::Level::Info;
        }
        if (lower == "warn" || lower == "warning") {
            return Proxy::Log::Level::Warn;
        }
        if (lower == "error") {
            return Proxy::Log::Level::Error;
        }
        if (lower == "critical") {
            return Proxy::Log::Level::Critical;
        }
        if (lower == "off") {
            return Proxy::Log::Level::Off;
        }
        return std::nullopt;
    }

    std::optional<Proxy::Log::LogFilenameMode> parseFilenameMode(std::string_view modeStr)
    {
        std::string lower;
        lower.reserve(modeStr.size());
        for (char c : modeStr) {
            lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        if (lower == "none") {
            return Proxy::Log::LogFilenameMode::None;
        }
        if (lower == "stem") {
            return Proxy::Log::LogFilenameMode::Stem;
        }
        if (lower == "full") {
            return Proxy::Log::LogFilenameMode::Full;
        }
        return std::nullopt;
    }

} // namespace

HandlerRunner::HandlerRunner(IHandler& handler) noexcept
    : m_handler(handler)
{
}

HandlerRunner::~HandlerRunner()
{
    stop();
    wait();
    PosixSignalManager::release(this);
}

bool HandlerRunner::configure(const Config::Configuration& config)
{
    const auto defaultPool = m_handler.backend().bufferPool();
    const auto blockSize = static_cast<std::size_t>(
        config.getOr<std::uint64_t>("memory.pool_block_size", defaultPool->blockSize()));
    const auto blockCount = static_cast<std::size_t>(
        config.getOr<std::uint64_t>("memory.pool_block_count", defaultPool->blockCount()));
    if (blockSize != defaultPool->blockSize() || blockCount != defaultPool->blockCount()) {
        m_handler.backend().setBufferPool(std::make_shared<Common::Memory::BufferPool>(
            blockSize > 0 ? blockSize : Common::Memory::BufferPool::DefaultBlockSize,
            blockCount > 0 ? blockCount : Common::Memory::BufferPool::DefaultBlockCount));
    }

    setExecutionModel(parseExecutionModel(config));
    configureLogging(config);
    configureTelemetry(config);

    const int readyTimeoutMs = std::max(0, config.getOr<int>("channel.ready_timeout_ms", 2000));
    m_readyTimeout = std::chrono::milliseconds(readyTimeoutMs);

    return m_handler.configure(config);
}

void HandlerRunner::configureLogging(const Config::Configuration& config)
{
    if (const auto levelStr = config.get<std::string>("log.level")) {
        if (const auto level = parseLogLevel(*levelStr)) {
            Proxy::Log::setLevel(*level);
        }
    }

    Proxy::Log::LogFormatOptions options;
    if (const auto modeStr = config.get<std::string>("log.filename")) {
        if (const auto mode = parseFilenameMode(*modeStr)) {
            options.filename = *mode;
        }
    }
    options.includeFunction = config.getOr<bool>("log.function", options.includeFunction);
    options.includeLine = config.getOr<bool>("log.line", options.includeLine);
    options.includeColumn = config.getOr<bool>("log.column", options.includeColumn);
    Proxy::Log::setFormatOptions(options);
}

void HandlerRunner::configureTelemetry(const Config::Configuration& config)
{
    std::string statsdHost = config.getOr<std::string>("telemetry.statsd.host", config.getOr<std::string>("telemetry.host", ""));
    uint16_t statsdPort = static_cast<uint16_t>(config.getOr<int>("telemetry.statsd.port", config.getOr<int>("telemetry.port", 8125)));
    std::string prefix = config.getOr<std::string>("telemetry.prefix", "proxy");
    int intervalMs = config.getOr<int>("telemetry.interval_ms", 1000);

    // Check environment variables as fallback when not configured in JSON
    if (statsdHost.empty()) {
        const char* envHost = std::getenv("PROXY_TELEMETRY_HOST");
        if (envHost && *envHost) {
            statsdHost = envHost;
            const char* envPort = std::getenv("PROXY_TELEMETRY_PORT");
            if (envPort && *envPort) {
                statsdPort = static_cast<uint16_t>(std::atoi(envPort));
            }
        }
    }

    if (!statsdHost.empty()) {
        PROXY_LOG_INFO("StatsD exporter initialized to {host}:{port} (prefix: '{prefix}', flush interval: {intervalMs}ms)",
            statsdHost, statsdPort, prefix, intervalMs);

        m_telemetryExporter = std::make_unique<Telemetry::StatsDExporter>(statsdHost, statsdPort, prefix);
        m_telemetryExporter->start(std::chrono::milliseconds(intervalMs));
    }
}

void HandlerRunner::setExecutionModel(const ExecutionModel& model)
{
    model.match(
        [this](const SequentialModel& m) {
            m_strategy = std::make_unique<Threading::SequentialStrategy>(m.maxBatchSize);
        },
        [this](const ThreadPoolModel& m) {
            m_strategy = std::make_unique<Threading::ThreadPoolStrategy>(
                m.poolSize, m.strictFifo, m.serializeHandlerAccess);
        },
        [this](const DedicatedThreadModel& m) {
            m_strategy = std::make_unique<Threading::DedicatedThreadStrategy>(m.serializeHandlerAccess);
        });
}

void HandlerRunner::setExecutionStrategy(std::unique_ptr<Threading::IExecutionStrategy> strategy)
{
    m_strategy = std::move(strategy);
}

void HandlerRunner::ensureStrategy()
{
    if (!m_strategy) {
        m_strategy = std::make_unique<Threading::DedicatedThreadStrategy>();
    }
}

void HandlerRunner::start()
{
    startAsync();
    wait();
}

void HandlerRunner::waitForOutputChannelsReady(bool registerSignals)
{
    if (m_readyTimeout.count() <= 0) {
        return;
    }

    auto& channels = m_handler.backend().channels();
    if (channels.outputChannelCount() == 0) {
        return;
    }

    const auto* rejectPtr = m_handler.rejectChannel().get();
    auto allReady = [&]() {
        bool ready = true;
        channels.forEachOutputChannel([&](::Backend::IOutputChannel& ch) {
            if (&ch == rejectPtr) {
                return;
            }
            if (!ch.isReady()) {
                ready = false;
            }
        });
        return ready;
    };

    if (allReady()) {
        return;
    }

    const auto deadline = std::chrono::steady_clock::now() + m_readyTimeout;
    constexpr auto pollInterval = std::chrono::milliseconds(5);
    while (true) {
        if (m_stopRequested.load(std::memory_order_acquire)
            || (registerSignals && PosixSignalManager::isShutdownRequested())) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            break;
        }
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
        std::this_thread::sleep_for(std::min(pollInterval, std::max(std::chrono::milliseconds(1), remaining)));
        if (allReady()) {
            return;
        }
    }

    channels.forEachOutputChannel([&](::Backend::IOutputChannel& ch) {
        if (&ch != rejectPtr && !ch.isReady()) {
            PROXY_LOG_WARN("Output channel '{channel}' not ready after {timeoutMs}ms; starting anyway",
                ch.name(), m_readyTimeout.count());
        }
    });
}

void HandlerRunner::startAsync(bool registerSignals)
{
    ensureStrategy();
    m_stopRequested.store(false, std::memory_order_release);

    if (registerSignals) {
        PosixSignalManager::acquire(this);
    }
    try {
        waitForOutputChannelsReady(registerSignals);
        PROXY_LOG_INFO("Event loop started", Proxy::Log::LogField("inputChannelCount", m_handler.inputChannelCount()));
        m_strategy->start(m_handler);
        m_shutdownThread = Common::Compat::jthread([this, registerSignals](Common::Compat::stop_token stopToken) {
            while (!stopToken.stop_requested()) {
                if (m_stopRequested.load(std::memory_order_acquire)
                    || (registerSignals && PosixSignalManager::isShutdownRequested())) {
                    m_strategy->stop();
                    break;
                }
                if (!m_strategy->isRunning()) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            m_strategy->wait();
        });
    } catch (...) {
        m_strategy->stop();
        m_strategy->wait();
        if (registerSignals) {
            PosixSignalManager::release(this);
        }
        throw;
    }

    m_handler.backend().onHandlerStarted();
}

void HandlerRunner::wait()
{
    if (m_shutdownThread.joinable()) {
        m_shutdownThread.join();
    } else if (m_strategy) {
        m_strategy->wait();
    }
    PosixSignalManager::release(this);
}

void HandlerRunner::stop()
{
    m_stopRequested.store(true, std::memory_order_release);
}

bool HandlerRunner::isRunning() const noexcept
{
    return m_strategy && m_strategy->isRunning();
}

} // namespace Core::Handler
