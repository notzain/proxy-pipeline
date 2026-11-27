#pragma once

#include "core/handler/SourceHandler.hpp"
#include <chrono>
#include <filesystem>
#include <string>
#include <unordered_set>

namespace Proxy::Handler {

/**
 * @brief External ingress handler that maps files from a watch directory and emits them as `MessageView` payloads.
 */
class FileIngressHandler : public Core::Handler::SourceHandler {
public:
    using Core::Handler::SourceHandler::SourceHandler;
    ~FileIngressHandler() override = default;

    bool onConfigure(const Core::Config::Configuration& config) override;

    [[nodiscard]] Core::Handler::HandlerRole role() const noexcept override
    {
        return Core::Handler::HandlerRole::ExternalIngress;
    }

    void step() override;

private:
    void processWatchDirectory();

    std::filesystem::path m_watchDir;
    std::unordered_set<std::string> m_forwardedFiles;
    bool m_deleteSource { true };
    std::chrono::milliseconds m_pollInterval { 50 };
    std::chrono::steady_clock::time_point m_lastPollTime { };
};

} // namespace Proxy::Handler
