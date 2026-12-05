#pragma once

#include "backend/message/MessageView.hpp"
#include "common/compat/Span.hpp"
#include "common/io/UniqueFd.hpp"
#include "common/types/Result.hpp"
#include "core/io/FileType.hpp"
#include "core/io/PayloadFile.hpp"
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

namespace Core::Io {

/**
 * @brief Desired access mode for a materialized payload file.
 */
enum class PayloadAccess : std::uint8_t {
    ReadOnly,
    ReadWrite
};

/**
 * @brief Options controlling how a message payload is materialized to the filesystem.
 */
struct PayloadFileOptions {
    /** Optional file suffix (e.g. ".zip", ".png") for inspectors that inspect extensions. */
    std::string_view extensionHint;
    /** Requested access mode. ReadWrite always stages an isolated writable copy. */
    PayloadAccess access { PayloadAccess::ReadOnly };
    /** When true and `extensionHint` is empty, infers the extension via `detectFileType()`. */
    bool autoDetectExtension { false };
    /** Optional candidate table used when `autoDetectExtension` is true. */
    Common::Compat::span<const FileType> detectCandidates { defaultFileTypes() };
};

/**
 * @brief Error details returned when payload materialization fails.
 */
struct MaterializeError {
    std::error_code code;
    std::string message;
};

/**
 * @brief Materializes `Backend::MessageView` payloads into RAII-managed temporary files (`tmpfs`).
 *
 * Keeps handlers completely decoupled from transport backings: handlers request a `PayloadFile`
 * for an in-flight message, pass `file.path()` to any path-based inspector, and rely on RAII
 * destruction to unlink the staged file.
 *
 * Defaults to `/dev/shm/proxy_payloads` when `/dev/shm` is available (RAM-backed `tmpfs` on Linux),
 * falling back to `std::filesystem::temp_directory_path() / "proxy_payloads"`.
 * Thread-safe for concurrent `materialize()` calls across worker threads.
 */
class PayloadFileMaterializer {
public:
    /**
     * @brief Constructs a materializer using @p stagingDir (or the platform default `tmpfs` directory if empty).
     */
    explicit PayloadFileMaterializer(std::filesystem::path stagingDir = { });
    ~PayloadFileMaterializer() noexcept = default;

    PayloadFileMaterializer(const PayloadFileMaterializer&) = delete;
    PayloadFileMaterializer& operator=(const PayloadFileMaterializer&) = delete;

    /**
     * @brief Returns the default staging directory (`/dev/shm/proxy_payloads` if available, else temp dir).
     */
    [[nodiscard]] static std::filesystem::path defaultStagingDirectory();

    /**
     * @brief Returns the staging directory configured on this materializer.
     */
    [[nodiscard]] const std::filesystem::path& stagingDirectory() const noexcept { return m_stagingDir; }

    /**
     * @brief Materializes raw payload bytes into a scoped `PayloadFile`.
     */
    [[nodiscard]] Common::Types::Result<PayloadFile, MaterializeError> materialize(
        Common::Compat::span<const std::byte> payload,
        PayloadFileOptions options = { }) const;

    /**
     * @brief Materializes @p message's payload into a scoped `PayloadFile`.
     */
    [[nodiscard]] Common::Types::Result<PayloadFile, MaterializeError> materialize(
        const ::Backend::MessageView& message,
        PayloadFileOptions options = { }) const;

private:
    static std::string sanitizeExtension(std::string_view ext);

    std::filesystem::path m_stagingDir;
    Common::Io::UniqueFd m_dirFd;
    std::uint64_t m_instanceId { 0 };
    mutable std::atomic<std::uint64_t> m_sequence { 0 };
};

} // namespace Core::Io
