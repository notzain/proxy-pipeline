#pragma once

#include "backend/channel/IInputChannel.hpp"
#include "backend/file/FileTransportMode.hpp"
#include "backend/memory/StagedPoolWindow.hpp"
#include "common/memory/BufferPool.hpp"
#include <deque>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>

namespace Proxy::Backend::File {

using Common::Net::BatchResult;
using Common::Net::BytesResult;

class FileDirectoryWatcher;
class FileLogReader;
struct FileInFlightRegistry;

/**
 * @brief Input channel for file-based backend watching a directory.
 */
class FileInputChannel : public ::Backend::IInputChannel {
public:
    FileInputChannel(
        std::string name,
        std::filesystem::path watchDir,
        std::shared_ptr<Common::Memory::BufferPool> pool = nullptr,
        FileTransportMode mode = FileTransportMode::File,
        FileLogOptions logOptions = { });
    ~FileInputChannel() override;

    BatchResult receiveBatch(
        Common::Compat::span<::Backend::IngressFrame> frames,
        Timeout timeout) override;

private:
    bool scanDirectory(std::error_code& outError);
    BatchResult receiveLogBatch(
        Common::Compat::span<::Backend::IngressFrame> frames,
        Timeout timeout);

    std::filesystem::path m_watchDir;
    FileTransportMode m_mode { FileTransportMode::File };
    ::Backend::StagedPoolWindow<64> m_poolWindow;
    std::shared_ptr<FileInFlightRegistry> m_inFlight;
    std::unique_ptr<FileDirectoryWatcher> m_watcher;
    std::unique_ptr<FileLogReader> m_logReader;
    std::deque<std::string> m_pendingFiles;
    std::deque<::Backend::IngressFrame> m_bufferedFrames;
};

} // namespace Proxy::Backend::File
