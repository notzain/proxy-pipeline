#include "FileIngressHandler.hpp"
#include "backend/channel/IOutputChannel.hpp"
#include "backend/message/MessageView.hpp"
#include "common/io/MappedFile.hpp"
#include "core/config/Configuration.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <string>
#include <vector>

namespace Proxy::Handler {

bool FileIngressHandler::onConfigure(const Core::Config::Configuration& config)
{
    auto watchDir = config.get<std::string>("file.watch_dir");
    if (!watchDir || watchDir->empty()) {
        PROXY_LOG_ERROR("FileIngressHandler requires 'file.watch_dir'");
        return false;
    }
    m_watchDir = *watchDir;

    m_deleteSource = config.getOr<bool>("file.delete_source", true);
    m_pollInterval = std::chrono::milliseconds(
        std::max(1, config.getOr<int>("file.poll_interval_ms", 50)));
    m_lastPollTime = std::chrono::steady_clock::now() - m_pollInterval;

    std::error_code ec;
    std::filesystem::create_directories(m_watchDir, ec);
    if (ec) {
        PROXY_LOG_ERROR("Failed to create watch directory '{}': {}", m_watchDir.string(), ec.message());
        return false;
    }

    PROXY_LOG_INFO("FileIngressHandler watching '{}' (delete_source: {})",
        m_watchDir.string(), m_deleteSource);
    return true;
}

void FileIngressHandler::step()
{
    const auto now = std::chrono::steady_clock::now();
    if (now - m_lastPollTime < m_pollInterval) {
        return;
    }
    m_lastPollTime = now;

    processWatchDirectory();
}

void FileIngressHandler::processWatchDirectory()
{
    std::error_code ec;
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(m_watchDir, ec)) {
        if (ec || !entry.is_regular_file(ec)) {
            continue;
        }
        const auto name = entry.path().filename().string();
        if (name.empty() || name[0] == '.') {
            continue;
        }
        files.push_back(entry.path());
    }
    std::sort(files.begin(), files.end());

    for (const auto& filePath : files) {
        const std::string pathStr = filePath.string();
        if (!m_deleteSource && m_forwardedFiles.count(pathStr) != 0) {
            continue;
        }

        const auto fileSize = std::filesystem::file_size(filePath, ec);
        if (ec) {
            continue;
        }

        bool sent = false;
        if (fileSize == 0) {
            const Backend::MessageView emptyView(Common::Compat::span<const std::byte> { });
            sent = outputChannel().send(emptyView);
        } else if (auto mapped = Common::Io::MappedFile::open(pathStr)) {
            const Backend::MessageView view(mapped->span());
            sent = outputChannel().send(view);
        }

        if (sent) {
            if (m_deleteSource) {
                std::filesystem::remove(filePath, ec);
            } else {
                m_forwardedFiles.insert(pathStr);
            }
        }
    }
}

} // namespace Proxy::Handler
