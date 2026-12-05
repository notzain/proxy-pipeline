#pragma once

#include "backend/channel/IOutputChannel.hpp"
#include "backend/file/FileTransportMode.hpp"
#include "common/compat/Span.hpp"
#include "common/io/UniqueFd.hpp"
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>

namespace Proxy::Backend::File {

class FileLogWriter;

/**
 * @brief Output channel for file-based backend writing files to a directory.
 */
class FileOutputChannel : public ::Backend::IOutputChannel {
public:
    FileOutputChannel(
        std::string name,
        std::filesystem::path outputDir,
        FileTransportMode mode = FileTransportMode::File,
        FileLogOptions logOptions = { });
    ~FileOutputChannel() override;

    using ::Backend::IOutputChannel::send;
    using ::Backend::IOutputChannel::sendBatch;

    bool send(Common::Compat::span<const std::byte> message) override;
    std::size_t sendBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages) override;

private:
    std::filesystem::path m_outputDir;
    Common::Io::UniqueFd m_dirFd;
    FileTransportMode m_mode { FileTransportMode::File };
    std::uint64_t m_instanceId { 0 };
    std::atomic<std::uint64_t> m_sequence { 0 };
    std::unique_ptr<FileLogWriter> m_logWriter;
};

} // namespace Proxy::Backend::File
