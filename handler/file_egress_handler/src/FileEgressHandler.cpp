#include "FileEgressHandler.hpp"
#include "backend/message/MessageView.hpp"
#include "common/io/MappedFile.hpp"
#include "core/config/Configuration.hpp"
#include "log/Log.hpp"
#include <cerrno>
#include <cstring>
#include <fmt/core.h>
#include <string>

namespace Proxy::Handler {

bool FileEgressHandler::onConfigure(const Core::Config::Configuration& config)
{
    auto outputDir = config.get<std::string>("file.output_dir");
    if (!outputDir || outputDir->empty()) {
        PROXY_LOG_ERROR("FileEgressHandler requires 'file.output_dir'");
        return false;
    }
    m_outputDir = *outputDir;

    std::error_code ec;
    std::filesystem::create_directories(m_outputDir, ec);
    if (ec) {
        PROXY_LOG_ERROR("Failed to create output directory '{}': {}", m_outputDir.string(), ec.message());
        return false;
    }

    PROXY_LOG_INFO("FileEgressHandler writing to '{}'", m_outputDir.string());
    return true;
}

Backend::MessageResult FileEgressHandler::onMessageReceived(
    std::string_view /*channelName*/,
    const Backend::MessageView& message)
{
    const std::uint64_t id = m_nextOutputId.fetch_add(1, std::memory_order_relaxed);
    const auto destPath = m_outputDir / fmt::format("msg_{:016x}.bin", id);
    if (!Common::Io::MappedFile::write(destPath.string(), message.payload())) {
        PROXY_LOG_ERROR("Failed to write output file '{}': {}", destPath.string(), std::strerror(errno));
        return Backend::Dropped {
            .reason = "Failed to write message payload to output directory",
            .errorCode = 500
        };
    }
    return Backend::Consumed { };
}

} // namespace Proxy::Handler
