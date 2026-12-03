#include "backend/file/FileInputChannel.hpp"
#include "backend/memory/Lease.hpp"
#include "backend/memory/Settlement.hpp"
#include "common/io/MappedFile.hpp"
#include "log/Log.hpp"
#include <chrono>
#include <fstream>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <utility>

namespace Proxy::Backend::File {

struct FileInFlightRegistry {
    std::mutex mutex;
    std::unordered_set<std::string> activeFiles;
};

namespace {

    struct FileLeaseContext {
        std::shared_ptr<FileInFlightRegistry> registry;
        std::filesystem::path filePath;
        std::string pathKey;
        std::shared_ptr<Common::Memory::BufferPool> pool;
        std::uint32_t blockIndex { 0 };
        bool hasPoolBlock { false };
    };

    std::string_view describeFileLease(const void* raw) noexcept
    {
        const auto* const ctx = static_cast<const FileLeaseContext*>(raw);
        return (ctx != nullptr && ctx->hasPoolBlock) ? "file:pooled" : "file:mmap";
    }

    void settleFileLease(void* raw, ::Backend::Settlement outcome) noexcept
    {
        auto* const ctx = static_cast<FileLeaseContext*>(raw);
        if (ctx == nullptr) {
            return;
        }

        try {
            if (outcome == ::Backend::Settlement::Ack || outcome == ::Backend::Settlement::Reject) {
                std::error_code rmEc;
                std::filesystem::remove(ctx->filePath, rmEc);
                if (rmEc) {
                    PROXY_LOG_WARN("Could not delete settled file '{filePath}': {errorMessage}",
                        ctx->pathKey, rmEc.message());
                } else {
                    PROXY_LOG_DEBUG("Deleted settled file '{filePath}'", ctx->pathKey);
                }
            }

            if (ctx->registry) {
                std::lock_guard<std::mutex> lock(ctx->registry->mutex);
                ctx->registry->activeFiles.erase(ctx->pathKey);
            }
        } catch (...) {
        }
    }

    void deleteFileLease(void* raw) noexcept
    {
        auto* const ctx = static_cast<FileLeaseContext*>(raw);
        if (ctx == nullptr) {
            return;
        }
        if (ctx->hasPoolBlock && ctx->pool) {
            ctx->pool->release(ctx->blockIndex);
            ctx->pool.reset();
            ctx->hasPoolBlock = false;
        }
        delete ctx;
    }

    bool readFileIntoBuffer(
        const std::filesystem::path& filePath,
        std::size_t fileSize,
        Common::Compat::span<std::byte> destination,
        std::error_code& outError)
    {
        std::ifstream file(filePath, std::ios::binary);
        if (!file.is_open()) {
            outError = std::make_error_code(std::errc::io_error);
            return false;
        }

        if (fileSize > destination.size()) {
            outError = std::make_error_code(std::errc::message_size);
            return false;
        }

        if (fileSize > 0) {
            file.read(reinterpret_cast<char*>(destination.data()), static_cast<std::streamsize>(fileSize));
            if (!file) {
                outError = std::make_error_code(std::errc::io_error);
                return false;
            }
        }
        return true;
    }

} // namespace

FileInputChannel::FileInputChannel(
    std::string name,
    std::filesystem::path watchDir,
    std::shared_ptr<Common::Memory::BufferPool> pool)
    : ::Backend::IInputChannel(std::move(name))
    , m_watchDir(std::move(watchDir))
    , m_poolWindow(std::move(pool))
    , m_inFlight(std::make_shared<FileInFlightRegistry>())
{
    std::error_code ec;
    std::filesystem::create_directories(m_watchDir, ec);
    PROXY_LOG_INFO("Watching directory: '{directory}'", m_watchDir.string());
}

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

    const auto failBatch = [&](std::size_t received, std::size_t poolUsed, std::error_code ec) {
        m_poolWindow.consumeFirst(poolUsed);
        return BatchResult::err({ received, Common::Net::ReceiveFailure { ec } });
    };

    const auto startTime = std::chrono::steady_clock::now();
    std::size_t received = 0;
    std::size_t poolUsed = 0;

    while (true) {
        std::error_code ec;
        std::filesystem::directory_iterator entry(m_watchDir, ec);
        if (ec) {
            return failBatch(received, poolUsed, ec);
        }

        const std::filesystem::directory_iterator end;
        for (; entry != end && received < batchSize; entry.increment(ec)) {
            if (ec) {
                return failBatch(received, poolUsed, ec);
            }
            if (!entry->is_regular_file(ec)) {
                if (ec) {
                    return failBatch(received, poolUsed, ec);
                }
                continue;
            }

            const auto& filePath = entry->path();
            const std::string fileName = filePath.filename().string();
            if (fileName.empty() || fileName[0] == '.') {
                continue;
            }

            const std::string pathStr = filePath.string();
            {
                std::lock_guard<std::mutex> lock(m_inFlight->mutex);
                if (!m_inFlight->activeFiles.insert(pathStr).second) {
                    continue;
                }
            }

            const auto releaseInFlight = [&]() {
                std::lock_guard<std::mutex> lock(m_inFlight->mutex);
                m_inFlight->activeFiles.erase(pathStr);
            };

            const auto rawFileSize = std::filesystem::file_size(filePath, ec);
            if (ec) {
                releaseInFlight();
                return failBatch(received, poolUsed, ec);
            }

            const auto fileSize = static_cast<std::size_t>(rawFileSize);
            auto& poolSlot = m_poolWindow[poolUsed];

            if (fileSize <= poolSlot.writable.size()) {
                if (!readFileIntoBuffer(filePath, fileSize, poolSlot.writable, ec)) {
                    releaseInFlight();
                    return failBatch(received, poolUsed, ec);
                }

                auto* ctx = new (std::nothrow) FileLeaseContext {
                    m_inFlight,
                    filePath,
                    pathStr,
                    m_poolWindow.pool(),
                    poolSlot.blockIndex,
                    true
                };
                if (ctx == nullptr) {
                    releaseInFlight();
                    return failBatch(received, poolUsed, std::make_error_code(std::errc::not_enough_memory));
                }
                poolSlot.pool = nullptr;

                const auto span = Common::Compat::span<const std::byte>(poolSlot.writable.data(), fileSize);
                poolSlot.writable = { };
                auto lease = ::Backend::Lease::make<FileLeaseContext, &settleFileLease, &deleteFileLease, &describeFileLease>(ctx);
                frames[received].assign(span, std::move(lease), ::Backend::PayloadFormat::Enveloped);
                ++poolUsed;
                ++received;
            } else {
                auto mapped = Common::Io::MappedFile::open(pathStr);
                if (!mapped) {
                    releaseInFlight();
                    return failBatch(received, poolUsed, std::make_error_code(std::errc::io_error));
                }

                auto* ctx = new (std::nothrow) FileLeaseContext {
                    m_inFlight,
                    filePath,
                    pathStr,
                    nullptr,
                    0,
                    false
                };
                if (ctx == nullptr) {
                    releaseInFlight();
                    return failBatch(received, poolUsed, std::make_error_code(std::errc::not_enough_memory));
                }

                auto lease = ::Backend::Lease::make<FileLeaseContext, &settleFileLease, &deleteFileLease, &describeFileLease>(ctx);
                frames[received].assign(std::move(*mapped), std::move(lease), ::Backend::PayloadFormat::Enveloped);
                ++received;
            }
        }
        if (ec) {
            return failBatch(received, poolUsed, ec);
        }

        if (received > 0) {
            m_poolWindow.consumeFirst(poolUsed);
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
