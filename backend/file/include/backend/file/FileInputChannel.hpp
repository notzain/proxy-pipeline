#pragma once

#include "backend/channel/IInputChannel.hpp"
#include "backend/memory/StagedPoolWindow.hpp"
#include "common/memory/BufferPool.hpp"
#include <filesystem>
#include <memory>

namespace Proxy::Backend::File {

using Common::Net::BatchResult;
using Common::Net::BytesResult;

struct FileInFlightRegistry;

/**
 * @brief Input channel for file-based backend watching a directory.
 */
class FileInputChannel : public ::Backend::IInputChannel {
public:
    FileInputChannel(
        std::string name,
        std::filesystem::path watchDir,
        std::shared_ptr<Common::Memory::BufferPool> pool = nullptr);
    ~FileInputChannel() override = default;

    BatchResult receiveBatch(
        Common::Compat::span<::Backend::IngressFrame> frames,
        Timeout timeout) override;

private:
    std::filesystem::path m_watchDir;
    ::Backend::StagedPoolWindow<8> m_poolWindow;
    std::shared_ptr<FileInFlightRegistry> m_inFlight;
};

} // namespace Proxy::Backend::File
