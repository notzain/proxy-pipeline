#include "PrintHandler.hpp"
#include "backend/IBackend.hpp"
#include "core/config/Configuration.hpp"
#include "core/handler/HandlerRunner.hpp"
#include "log/Log.hpp"
#include <filesystem>
#include <memory>

int main(int argc, char* argv[])
{
    std::filesystem::path configPath = "proxy.conf";
    if (argc > 1) {
        configPath = argv[1];
    }

    PROXY_LOG_INFO("Starting PrintHandler executable...");
    PROXY_LOG_INFO("Loading configuration from: {}", configPath.string());

    // Configuration is always read from file - applications never hardcode their own properties
    auto configOpt = Core::Config::Configuration::fromJsonFile(configPath);
    if (!configOpt) {
        PROXY_LOG_CRITICAL("Failed to load configuration file");
        return 1;
    }
    auto config = std::move(*configOpt);

    // Backend created via link-time resolution and configured purely from file (also initializes backend-specific logging)
    std::unique_ptr<::Backend::IBackend> backend = ::Backend::createBackend();
    backend->configure(config);

    Proxy::Handler::PrintHandler handler(*backend);
    Core::Handler::HandlerRunner runner(handler);
    if (!runner.configure(config)) {
        return 1;
    }

    PROXY_LOG_INFO("PrintHandler initialized successfully. Starting event loop...");
    // Start the event loop (handles SIGINT / Ctrl+C to cleanly stop)
    runner.start();

    PROXY_LOG_INFO("PrintHandler exiting cleanly.");
    return 0;
}
