#pragma once

#include <cstddef>
#include <filesystem>

namespace Core::Io {

/**
 * @brief Move-only RAII handle owning a filesystem view of a single message payload.
 *
 * Abstracts away how the file was produced (e.g. `tmpfs` staging, `memfd_create`, or a future
 * zero-copy backend hook). Destroying the handle invokes its cleanup callback (such as unlinking
 * the staged file).
 */
class PayloadFile {
public:
    using CleanupFn = void (*)(void*, const std::filesystem::path&) noexcept;

    PayloadFile() noexcept = default;
    PayloadFile(
        std::filesystem::path path,
        std::size_t size,
        void* cleanupCtx = nullptr,
        CleanupFn cleanup = nullptr) noexcept;

    ~PayloadFile() noexcept;

    PayloadFile(const PayloadFile&) = delete;
    PayloadFile& operator=(const PayloadFile&) = delete;

    PayloadFile(PayloadFile&& other) noexcept;
    PayloadFile& operator=(PayloadFile&& other) noexcept;

    /**
     * @brief Returns the filesystem path exposing the payload bytes.
     */
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return m_path; }

    /**
     * @brief Returns the size of the materialized payload in bytes.
     */
    [[nodiscard]] std::size_t size() const noexcept { return m_size; }

    /**
     * @brief Returns true if this handle holds a valid filesystem path.
     */
    [[nodiscard]] bool valid() const noexcept { return !m_path.empty(); }
    explicit operator bool() const noexcept { return valid(); }

    /**
     * @brief Runs cleanup immediately and resets this handle to empty.
     */
    void reset() noexcept;

private:
    std::filesystem::path m_path;
    std::size_t m_size { 0 };
    void* m_cleanupCtx { nullptr };
    CleanupFn m_cleanup { nullptr };
};

} // namespace Core::Io
