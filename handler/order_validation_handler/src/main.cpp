#include "OrderValidationHandler.hpp"
#include "backend/IBackend.hpp"
#include "core/config/Configuration.hpp"
#include "core/handler/HandlerRunner.hpp"
#include "log/Log.hpp"
#include <filesystem>
#include <memory>
#include <string>

int main(int argc, char* argv[])
{
    std::filesystem::path configPath = "proxy.conf";
    if (argc > 1) {
        configPath = argv[1];
    }

    PROXY_LOG_INFO("Starting OrderValidationHandler executable...");
    PROXY_LOG_INFO("Loading configuration from: {}", configPath.string());

    auto configOpt = Core::Config::Configuration::fromJsonFile(configPath);
    if (!configOpt) {
        PROXY_LOG_CRITICAL("Failed to load configuration file");
        return 1;
    }
    auto config = std::move(*configOpt);

    std::unique_ptr<::Backend::IBackend> backend = ::Backend::createBackend();
    backend->configure(config);

    Proxy::Handler::OrderValidationHandler handler(*backend);
    Core::Handler::HandlerRunner runner(handler);
    if (!runner.configure(config)) {
        return 1;
    }

    PROXY_LOG_INFO("OrderValidationHandler initialized successfully. Starting event loop...");
    runner.start();

    PROXY_LOG_INFO("OrderValidationHandler exiting cleanly.");
    return 0;
}
