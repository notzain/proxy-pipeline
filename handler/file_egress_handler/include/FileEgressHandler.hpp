#pragma once

#include "core/handler/SinkHandler.hpp"
#include <atomic>
#include <cstdint>
#include <filesystem>

namespace Proxy::Handler {

/**
 * @brief External egress handler that writes incoming `MessageView` payloads into an output directory.
 */
class FileEgressHandler : public Core::Handler::SinkHandler {
public:
    using Core::Handler::SinkHandler::SinkHandler;
    ~FileEgressHandler() override = default;

    bool onConfigure(const Core::Config::Configuration& config) override;

    [[nodiscard]] Core::Handler::HandlerRole role() const noexcept override
    {
        return Core::Handler::HandlerRole::ExternalEgress;
    }

    Backend::MessageResult onMessageReceived(std::string_view channelName, const Backend::MessageView& message) override;

private:
    std::filesystem::path m_outputDir;
    std::atomic<std::uint64_t> m_nextOutputId { 1 };
};

} // namespace Proxy::Handler
