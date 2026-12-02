#pragma once

#include "core/handler/IHandler.hpp"
#include <chrono>
#include <filesystem>
#include <string>
#include <unordered_set>

namespace Proxy::Handler {

/**
 * @brief External ingress handler that maps files from a watch directory and emits them as `MessageView` payloads.
 */
class FileIngressHandler : public Core::Handler::IHandler {
public:
    explicit FileIngressHandler(::Backend::IBackend& backend) noexcept
        : Core::Handler::IHandler(backend, Core::Handler::TopologySpec::source())
    {
    }
    ~FileIngressHandler() override = default;

    bool onConfigure(const Core::Config::Configuration& config) override;

    [[nodiscard]] Core::Handler::HandlerRole role() const noexcept override
    {
        return Core::Handler::HandlerRole::ExternalIngress;
    }

    Core::Handler::StepAction step() override;

private:
    void processWatchDirectory();

    std::filesystem::path m_watchDir;
    std::unordered_set<std::string> m_forwardedFiles;
    bool m_deleteSource { true };
    std::chrono::milliseconds m_pollInterval { 50 };
};

} // namespace Proxy::Handler
