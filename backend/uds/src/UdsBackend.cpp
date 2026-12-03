#include "backend/uds/UdsBackend.hpp"
#include "backend/uds/UdsDgramInputChannel.hpp"
#include "backend/uds/UdsDgramOutputChannel.hpp"
#include "backend/uds/UdsStreamInputChannel.hpp"
#include "backend/uds/UdsStreamOutputChannel.hpp"
#include <fmt/core.h>
#include <memory>
#include <utility>

#ifndef PROXY_UDS_USE_STREAM
#define PROXY_UDS_USE_STREAM 1
#endif

namespace Proxy::Backend::Uds {

UdsBackend::UdsBackend() = default;

UdsBackend::~UdsBackend() = default;

void UdsBackend::configure(const ::Backend::IConfig& config)
{
    m_socketPath = config.getOr<std::string>("uds.path", "/tmp/proxy_uds.sock");
}

std::unique_ptr<::Backend::IInputChannel> UdsBackend::createInputChannel(std::string_view name, const ::Backend::IConfig& config)
{
    std::string key = fmt::format("channel.{}.path", name);
    std::string defaultPath = fmt::format("/tmp/proxy_uds_{}.sock", name);
    std::string path = config.getOr<std::string>(key, config.getOr<std::string>("uds.path", defaultPath));

#if PROXY_UDS_USE_STREAM
    return std::make_unique<UdsStreamInputChannel>(std::string(name), std::move(path), bufferPool());
#else
    return std::make_unique<UdsDgramInputChannel>(std::string(name), std::move(path), bufferPool());
#endif
}

std::unique_ptr<::Backend::IOutputChannel> UdsBackend::createOutputChannel(std::string_view name, const ::Backend::IConfig& config)
{
    std::string key = fmt::format("channel.{}.dest_path", name);
    std::string fallbackKey = fmt::format("channel.{}.path", name);
    std::string defaultPath = fmt::format("/tmp/proxy_uds_{}.sock", name);

    std::string path = config.getOr<std::string>(
        key,
        config.getOr<std::string>(
            fallbackKey,
            config.getOr<std::string>("uds.dest_path", config.getOr<std::string>("uds.path", defaultPath))));

#if PROXY_UDS_USE_STREAM
    return std::make_unique<UdsStreamOutputChannel>(std::string(name), std::move(path));
#else
    return std::make_unique<UdsDgramOutputChannel>(std::string(name), std::move(path));
#endif
}

} // namespace Proxy::Backend::Uds

namespace Backend {

[[gnu::weak]] std::unique_ptr<IBackend> createBackend()
{
    return std::make_unique<Proxy::Backend::Uds::UdsBackend>();
}

} // namespace Backend
