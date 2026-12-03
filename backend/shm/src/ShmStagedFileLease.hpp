#pragma once

#include "backend/memory/Lease.hpp"
#include "backend/memory/Settlement.hpp"
#include "backend/message/PayloadFormat.hpp"
#include "common/io/MappedFile.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace Proxy::Backend::Shm {

/**
 * @brief 64-byte shared header prepended to SHM staged files for cross-process refcounting.
 */
struct alignas(64) StagedFileHeader {
    static constexpr std::uint32_t Magic = 0x53544746; // 'STGF'
    static constexpr std::uint32_t FlagPooled = 1U << 0;

    std::uint32_t magic { Magic };
    std::atomic<std::uint32_t> refCount { 1 };
    std::uint64_t payloadSize { 0 };
    std::uint32_t flags { 0 };
    std::uint32_t reserved0 { 0 };
    std::uint64_t timestampNs { 0 };
    std::uint8_t reserved[32] { 0 };
};

static_assert(sizeof(StagedFileHeader) == 64, "StagedFileHeader must be 64 bytes");

/**
 * @brief Settlement context for a refcounted SHM staged file (`MappedFileFrameBacking`).
 *
 * Decrements `StagedFileHeader::refCount` on settlement and unlinks `path` only when the
 * last owner releases its reference (unless `FlagPooled` is set).
 */
struct ShmStagedFileLease {
    std::string path;
    StagedFileHeader* header { nullptr };
    const std::byte* payloadPtr { nullptr };
    std::size_t payloadSize { 0 };
    std::size_t mappedSize { 0 };
    ::Backend::PayloadFormat format { ::Backend::PayloadFormat::Raw };
    std::shared_ptr<Common::Io::MappedFile> cachedMapping { };
    ::Backend::Lease ringSlotLease { };
    bool settled { false };

    static void settle(void* raw, ::Backend::Settlement outcome) noexcept
    {
        auto* ctx = static_cast<ShmStagedFileLease*>(raw);
        if (!ctx || ctx->settled) {
            return;
        }
        ctx->settled = true;
        if (ctx->header != nullptr) {
            const bool isPooled = (ctx->header->flags & StagedFileHeader::FlagPooled) != 0;
            if (ctx->header->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1 && !isPooled) {
                std::error_code ec;
                std::filesystem::remove(ctx->path, ec);
            }
        }
        // Release the SHM ring slot only after the staged file frame has been settled,
        // keeping the descriptor recoverable in SHM if the consumer crashes mid-flight.
        ctx->ringSlotLease.settle(outcome);
    }

    static void destroy(void* raw) noexcept
    {
        delete static_cast<ShmStagedFileLease*>(raw);
    }

    [[nodiscard]] static std::string_view describe(const void* raw) noexcept
    {
        const auto* ctx = static_cast<const ShmStagedFileLease*>(raw);
        if (ctx != nullptr && ctx->header != nullptr && (ctx->header->flags & StagedFileHeader::FlagPooled) != 0) {
            return "shm:tier3(staged-pooled)";
        }
        return "shm:tier3(staged)";
    }
};

} // namespace Proxy::Backend::Shm
