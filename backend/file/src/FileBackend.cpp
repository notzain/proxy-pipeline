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
        if (value == "log") {
            return FileTransportMode::Log;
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
        const std::string fallbackStr = toString(defaultMode);
        const std::string configured = config.getOr<std::string>(modeKey, config.getOr<std::string>("file.mode", fallbackStr));
        return parseMode(configured, defaultMode);
    }

    FileLogOptions resolveLogOptions(std::string_view channelName, const ::Backend::IConfig& config)
    {
        FileLogOptions opts;
        const std::string segKey = fmt::format("channel.{}.segment_size_bytes", channelName);
        const auto defaultBytes = static_cast<std::int64_t>(opts.maxSegmentBytes);
        const std::int64_t configuredBytes = config.getOr<std::int64_t>(
            segKey, config.getOr<std::int64_t>("file.segment_size_bytes", defaultBytes));
        if (configuredBytes > 0) {
            opts.maxSegmentBytes = static_cast<std::size_t>(configuredBytes);
        }

        const std::string consumerKey = fmt::format("channel.{}.consumer_id", channelName);
        opts.consumerId = config.getOr<std::string>(
            consumerKey, config.getOr<std::string>("file.consumer_id", std::string(channelName)));
        return opts;
    }

} // namespace

void FileBackend::configure(const ::Backend::IConfig& config)
{
    m_watchDirectory = config.getOr<std::string>("file.path", "/tmp/proxy_file");
    m_defaultMode = parseMode(config.getOr<std::string>("file.mode", "log"), FileTransportMode::Log);

    std::error_code ec;
    std::filesystem::create_directories(m_watchDirectory, ec);
    PROXY_LOG_INFO("Watching directory: '{directory}' (mode={mode})",
        m_watchDirectory.string(),
        toString(m_defaultMode));
}

std::unique_ptr<::Backend::IInputChannel> FileBackend::createInputChannel(std::string_view name, const ::Backend::IConfig& config)
{
    std::string configKey = fmt::format("channel.{}.path", name);
    std::string defaultPath = fmt::format("/tmp/proxy_file_{}", name);

    std::string dirPath = config.getOr<std::string>(configKey, config.getOr<std::string>("file.path", defaultPath));
    const FileTransportMode mode = resolveChannelMode(name, config, m_defaultMode);
    const FileLogOptions logOpts = resolveLogOptions(name, config);
    return std::make_unique<FileInputChannel>(std::string(name), std::filesystem::path(dirPath), bufferPool(), mode, logOpts);
}

std::unique_ptr<::Backend::IOutputChannel> FileBackend::createOutputChannel(std::string_view name, const ::Backend::IConfig& config)
{
    std::string configKey = fmt::format("channel.{}.path", name);
    std::string defaultPath = fmt::format("/tmp/proxy_file_{}", name);

    std::string dirPath = config.getOr<std::string>(configKey, config.getOr<std::string>("file.path", defaultPath));
    const FileTransportMode mode = resolveChannelMode(name, config, m_defaultMode);
    const FileLogOptions logOpts = resolveLogOptions(name, config);
    return std::make_unique<FileOutputChannel>(std::string(name), std::filesystem::path(dirPath), mode, logOpts);
}

} // namespace Proxy::Backend::File

namespace Backend {

[[gnu::weak]] std::unique_ptr<IBackend> createBackend()
{
    return std::make_unique<Proxy::Backend::File::FileBackend>();
}

} // namespace Backend
