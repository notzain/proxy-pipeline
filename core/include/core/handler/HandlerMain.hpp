#pragma once

#include "backend/IBackend.hpp"
#include "core/config/Configuration.hpp"
#include "core/handler/HandlerRunner.hpp"
#include "log/Log.hpp"
#include <csignal>
#include <filesystem>
#include <memory>
#include <string_view>

namespace Core::Handler {

/**
 * @brief Standard process entry point for standalone Proxy handler executables.
 *
 * Parses the optional configuration file path (defaulting to `proxy.conf`),
 * loads the JSON configuration, instantiates and configures the link-time
 * `Backend::IBackend`, constructs `HandlerT`, and runs its supervised event loop.
 *
 * @tparam HandlerT Concrete handler type constructible from `Backend::IBackend&`.
 * @param argc Process argument count.
 * @param argv Process argument vector.
 * @param handlerName Human-readable handler name used in lifecycle logs.
 * @return Process exit code (0 on clean shutdown, non-zero on startup or fatal runtime failure).
 */
template <typename HandlerT>
int runHandlerMain(int argc, char* argv[], std::string_view handlerName)
{
#if defined(SIGPIPE)
    // Suppress SIGPIPE so broken TCP/UDS peer connections return EPIPE instead of terminating the process.
    std::signal(SIGPIPE, SIG_IGN);
#endif
    HandlerRunner::applyEnvironmentLogLevel();

    std::filesystem::path configPath = "proxy.conf";
    if (argc > 1 && argv[1] != nullptr && argv[1][0] != '\0') {
        configPath = argv[1];
    }

    PROXY_LOG_INFO("Starting {} executable...", handlerName);
    PROXY_LOG_INFO("Loading configuration from: {}", configPath.string());

    auto configOpt = Core::Config::Configuration::fromJsonFile(configPath);
    if (!configOpt) {
        PROXY_LOG_CRITICAL("Failed to load configuration file '{}'", configPath.string());
        return 1;
    }
    auto config = std::move(*configOpt);

    std::unique_ptr<::Backend::IBackend> backend = ::Backend::createBackend();
    if (!backend) {
        PROXY_LOG_CRITICAL("Failed to create transport backend for {}", handlerName);
        return 1;
    }
    backend->configure(config);

    HandlerT handler(*backend);
    HandlerRunner runner(handler);
    if (!runner.configure(config)) {
        PROXY_LOG_CRITICAL("Failed to configure {}", handlerName);
        return 1;
    }

    PROXY_LOG_INFO("{} initialized successfully. Starting event loop...", handlerName);
    runner.start();

    if (runner.hadFatalError()) {
        PROXY_LOG_CRITICAL("{} exiting due to fatal error.", handlerName);
        return 1;
    }

    PROXY_LOG_INFO("{} exiting cleanly.", handlerName);
    return 0;
}

} // namespace Core::Handler
