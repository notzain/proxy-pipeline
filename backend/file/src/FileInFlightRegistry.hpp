#pragma once

#include "common/compat/Span.hpp"
#include "common/io/MappedFile.hpp"
#include "common/io/UniqueFd.hpp"
#include "common/memory/BufferPool.hpp"
#include "common/memory/ObjectPool.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>

namespace Proxy::Backend::File {

struct FileInFlightRegistry;

/**
 * @brief Pooled lease context tracking a single in-flight raw file (`.dat`) until settlement.
 */
struct FileLeaseContext {
    std::shared_ptr<FileInFlightRegistry> registry;
    std::string fileName;
    std::shared_ptr<Common::Memory::BufferPool> pool;
    std::uint32_t blockIndex { 0 };
    bool hasPoolBlock { false };
};

/**
 * @brief Shared backing state for all zero-copy frames sliced out of one `.seg` batch segment file.
 *
 * Keeps the underlying `BufferPool` block or `MappedFile` alive until every sliced frame is destroyed,
 * and unlinks the `.seg` file once all sliced frames have settled.
 */
struct SegmentLeaseState {
    std::shared_ptr<FileInFlightRegistry> registry;
    std::string fileName;
    std::shared_ptr<Common::Memory::BufferPool> pool;
    std::uint32_t blockIndex { 0 };
    bool hasPoolBlock { false };
    Common::Io::MappedFile mappedFile;
    std::atomic<std::size_t> remainingFrames { 0 };

    ~SegmentLeaseState() noexcept
    {
        if (hasPoolBlock && pool) {
            pool->release(blockIndex);
            pool.reset();
            hasPoolBlock = false;
        }
    }
};

/**
 * @brief Pooled per-frame lease context referencing a parent `SegmentLeaseState`.
 */
struct SegmentFrameLeaseContext {
    std::shared_ptr<SegmentLeaseState> segment;
    Common::Compat::span<const std::byte> payload;
};

/**
 * @brief Shared state connecting FileInputChannel and its outstanding Leases.
 *
 * Held via `std::shared_ptr` so in-flight frames can safely unlink their file,
 * clear their active-file entry, and recycle their lease contexts even after
 * `FileInputChannel` has been destroyed.
 */
struct FileInFlightRegistry {
    Common::Io::UniqueFd dirFd;
    std::mutex mutex;
    std::set<std::string, std::less<>> activeFiles;
    Common::Memory::ObjectPool<FileLeaseContext> contextPool { 256, true };
    Common::Memory::ObjectPool<SegmentFrameLeaseContext> segmentFramePool { 256, true };
    std::uint64_t retryInstanceId { 0 };
    std::atomic<std::uint64_t> retrySequence { 0 };

    /**
     * @brief Returns true if @p fileName is currently in flight (caller holds `mutex`).
     */
    [[nodiscard]] bool isActiveLocked(std::string_view fileName) const noexcept
    {
        return activeFiles.find(fileName) != activeFiles.end();
    }

    /**
     * @brief Returns true if any file is currently in flight.
     */
    [[nodiscard]] bool hasActiveFiles() noexcept
    {
        std::lock_guard<std::mutex> lock(mutex);
        return !activeFiles.empty();
    }
};

} // namespace Proxy::Backend::File
