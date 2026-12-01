#include "backend/file/FileOutputChannel.hpp"
#include "common/diagnostics/RateLimitedLogging.hpp"
#include "log/Log.hpp"
#include <chrono>
#include <fmt/core.h>
#include <fstream>
#include <random>
#include <string>

namespace Proxy::Backend::File {

FileOutputChannel::FileOutputChannel(std::string name, std::filesystem::path outputDir)
    : ::Backend::IOutputChannel(std::move(name))
    , m_outputDir(std::move(outputDir))
{
    std::error_code ec;
    std::filesystem::create_directories(m_outputDir, ec);
    PROXY_LOG_INFO("Configured output directory: '{directory}'", m_outputDir.string());
}

bool FileOutputChannel::send(Common::Compat::span<const std::byte> message)
{
    std::error_code ec;
    std::filesystem::create_directories(m_outputDir, ec);

    const auto nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch())
                           .count();

    thread_local std::mt19937_64 rng(std::random_device { }());
    const auto randomSuffix = rng();

    std::string fileName = fmt::format("msg_{:016x}_{:016x}.dat", nowNs, randomSuffix);
    auto tempPath = m_outputDir / fmt::format(".tmp_{}", fileName);
    auto filePath = m_outputDir / fileName;

    std::ofstream out(tempPath, std::ios::binary);
    if (!out.is_open()) {
        const auto count = m_writeFailureCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (Common::Diagnostics::shouldLogEventCount(count)) {
            PROXY_LOG_ERROR("Failed to open temp message file '{filePath}'", tempPath.string(), count);
        }
        return false;
    }

    if (!message.empty()) {
        out.write(reinterpret_cast<const char*>(message.data()), static_cast<std::streamsize>(message.size()));
    }
    out.close();
    if (!out) {
        std::error_code rmEc;
        std::filesystem::remove(tempPath, rmEc);
        const auto count = m_writeFailureCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (Common::Diagnostics::shouldLogEventCount(count)) {
            PROXY_LOG_ERROR("Failed to write temp message file '{filePath}'", tempPath.string(), count);
        }
        return false;
    }

    std::filesystem::rename(tempPath, filePath, ec);
    if (ec) {
        std::error_code rmEc;
        std::filesystem::remove(tempPath, rmEc);
        const auto count = m_writeFailureCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (Common::Diagnostics::shouldLogEventCount(count)) {
            PROXY_LOG_ERROR("Failed to publish message file '{filePath}': {errorMessage}",
                filePath.string(), ec.message(), count);
        }
        return false;
    }

    PROXY_LOG_DEBUG("Wrote message file '{filePath}'", filePath.string(), message.size());
    return true;
}

} // namespace Proxy::Backend::File
