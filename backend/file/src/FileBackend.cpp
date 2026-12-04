#include "backend/file/FileBackend.hpp"
#include "backend/file/FileInputChannel.hpp"
#include "backend/file/FileOutputChannel.hpp"
#include "log/Log.hpp"
#include <fmt/core.h>
#include <memory>

namespace Proxy::Backend::File {

namespace {

    FileTransportMode parseMode(std::string_view value, FileTransportMode fallback) noexcept
    {
        if (value == "batch") {
            return FileTransportMode::Batch;
        }
        if (value == "file") {
            return FileTransportMode::File;
        }
        return fallback;
    }

    FileTransportMode resolveChannelMode(
        std::string_view channelName,
        const ::Backend::IConfig& config,
        FileTransportMode defaultMode)
    {
        const std::string modeKey = fmt::format("channel.{}.mode", channelName);
        const std::string fallbackStr = (defaultMode == FileTransportMode::Batch) ? "batch" : "file";
        const std::string configured = config.getOr<std::string>(modeKey, config.getOr<std::string>("file.mode", fallbackStr));
        return parseMode(configured, defaultMode);
    }

} // namespace

void FileBackend::configure(const ::Backend::IConfig& config)
{
    m_watchDirectory = config.getOr<std::string>("file.path", "/tmp/watch");
    m_defaultMode = parseMode(config.getOr<std::string>("file.mode", "file"), FileTransportMode::File);

    std::error_code ec;
    std::filesystem::create_directories(m_watchDirectory, ec);
    PROXY_LOG_INFO("Watching directory: '{directory}' (mode={mode})",
        m_watchDirectory.string(),
        m_defaultMode == FileTransportMode::Batch ? "batch" : "file");
}

std::unique_ptr<::Backend::IInputChannel> FileBackend::createInputChannel(std::string_view name, const ::Backend::IConfig& config)
{
    std::string configKey = fmt::format("channel.{}.path", name);
    std::string defaultPath = fmt::format("/tmp/watch/{}", name);

    std::string dirPath = config.getOr<std::string>(configKey, config.getOr<std::string>("file.path", defaultPath));
    const FileTransportMode mode = resolveChannelMode(name, config, m_defaultMode);
    return std::make_unique<FileInputChannel>(std::string(name), std::filesystem::path(dirPath), bufferPool(), mode);
}

std::unique_ptr<::Backend::IOutputChannel> FileBackend::createOutputChannel(std::string_view name, const ::Backend::IConfig& config)
{
    std::string configKey = fmt::format("channel.{}.path", name);
    std::string defaultPath = fmt::format("/tmp/watch/{}", name);

    std::string dirPath = config.getOr<std::string>(configKey, config.getOr<std::string>("file.path", defaultPath));
    const FileTransportMode mode = resolveChannelMode(name, config, m_defaultMode);
    return std::make_unique<FileOutputChannel>(std::string(name), std::filesystem::path(dirPath), mode);
}

} // namespace Proxy::Backend::File

namespace Backend {

[[gnu::weak]] std::unique_ptr<IBackend> createBackend()
{
    return std::make_unique<Proxy::Backend::File::FileBackend>();
}

} // namespace Backend
