#include "backend/file/FileInputChannel.hpp"
#include "backend/message/EnvelopeHeader.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <chrono>
#include <fstream>
#include <system_error>
#include <thread>
#include <utility>

namespace Proxy::Backend::File {

FileInputChannel::FileInputChannel(
    std::string name,
    std::filesystem::path watchDir,
    std::shared_ptr<Common::Memory::BufferPool> pool)
    : ::Backend::IInputChannel(std::move(name))
    , m_watchDir(std::move(watchDir))
    , m_poolWindow(std::move(pool))
{
    std::error_code ec;
    std::filesystem::create_directories(m_watchDir, ec);
    PROXY_LOG_INFO("Watching directory: '{directory}'", m_watchDir.string());
}

namespace {

    bool readAndRemoveFile(
        const std::filesystem::path& filePath,
        Common::Compat::span<std::byte> destination,
        std::size_t& outBytesRead,
        std::error_code& outError)
    {
        std::ifstream file(filePath, std::ios::binary | std::ios::ate);
        if (!file.is_open()) {
            outError = std::make_error_code(std::errc::io_error);
            return false;
        }

        const auto fileSize = file.tellg();
        if (fileSize < 0) {
            outError = std::make_error_code(std::errc::io_error);
            return false;
        }

        const auto maxBytes = std::min(destination.size(), ::Backend::MaxEnvelopeFrameBytes);
        if (fileSize > static_cast<std::streamoff>(maxBytes)) {
            file.close();
            std::error_code removeError;
            std::filesystem::remove(filePath, removeError);
            if (removeError) {
                PROXY_LOG_ERROR("Could not remove oversized input file '{filePath}': {errorMessage}",
                    filePath.string(), removeError.message());
            }
            outError = std::make_error_code(std::errc::message_size);
            return false;
        }

        outBytesRead = static_cast<std::size_t>(fileSize);
        file.seekg(0, std::ios::beg);
        file.read(reinterpret_cast<char*>(destination.data()), static_cast<std::streamsize>(outBytesRead));
        if (!file && outBytesRead != 0) {
            outError = std::make_error_code(std::errc::io_error);
            return false;
        }
        file.close();

        std::error_code rmEc;
        std::filesystem::remove(filePath, rmEc);
        if (rmEc) {
            PROXY_LOG_WARN("Could not delete processed file '{filePath}': {errorMessage}", filePath.string(), rmEc.message());
        } else {
            PROXY_LOG_DEBUG("Read and deleted processed file '{filePath}'", filePath.string());
        }
        return true;
    }

} // namespace

FileInputChannel::BatchResult FileInputChannel::receiveBatch(
    Common::Compat::span<::Backend::IngressFrame> frames,
    Timeout timeout)
{
    if (frames.empty()) {
        return BatchResult::err({ 0, Common::Net::ReceiveFailure { std::make_error_code(std::errc::invalid_argument) } });
    }
    for (auto& frame : frames) {
        frame.reset();
    }

    const std::size_t batchSize = m_poolWindow.prepare(frames.size());
    if (batchSize == 0) {
        return BatchResult::err({ 0, Common::Net::ReceiveTimeout { } });
    }

    const auto failBatch = [&](std::size_t received, std::error_code ec) {
        m_poolWindow.consumeFirst(received);
        return BatchResult::err({ received, Common::Net::ReceiveFailure { ec } });
    };

    const auto startTime = std::chrono::steady_clock::now();
    std::size_t received = 0;

    while (true) {
        std::error_code ec;
        std::filesystem::directory_iterator entry(m_watchDir, ec);
        if (ec) {
            return failBatch(received, ec);
        }

        const std::filesystem::directory_iterator end;
        for (; entry != end && received < batchSize; entry.increment(ec)) {
            if (ec) {
                return failBatch(received, ec);
            }
            if (!entry->is_regular_file(ec)) {
                if (ec) {
                    return failBatch(received, ec);
                }
                continue;
            }

            std::size_t bytesToRead = 0;
            if (!readAndRemoveFile(entry->path(), m_poolWindow[received].writable, bytesToRead, ec)) {
                return failBatch(received, ec);
            }

            m_poolWindow.assignFrame(received, frames[received], bytesToRead, ::Backend::PayloadFormat::Enveloped);
            ++received;
        }
        if (ec) {
            return failBatch(received, ec);
        }

        if (received > 0) {
            m_poolWindow.consumeFirst(received);
            return BatchResult::ok(received);
        }

        const auto elapsed = std::chrono::duration_cast<Timeout>(std::chrono::steady_clock::now() - startTime);
        if (elapsed >= timeout) {
            break;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    return BatchResult::err({ 0, Common::Net::ReceiveTimeout { } });
}

} // namespace Proxy::Backend::File
