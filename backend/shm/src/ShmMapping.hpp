#pragma once

#include "common/io/UniqueFd.hpp"
#include <cstddef>
#include <functional>
#include <string>

namespace Proxy::Backend::Shm {

/**
 * @brief RAII owner of a lock-coordinated, memory-mapped shared-memory backing file.
 *
 * Handles opening with `O_CLOEXEC | O_NOFOLLOW`, taking an exclusive `flock` during
 * first-touch creation/validation, verifying regular-file ownership and `0600` mode,
 * sizing via `ftruncate`, and unmapping cleanly on destruction or validation failure.
 */
class ShmMapping {
public:
    using InitOrValidateFn = std::function<bool(std::byte* base, bool isNewlyCreated)>;

    ShmMapping() noexcept = default;
    ~ShmMapping() noexcept;

    ShmMapping(const ShmMapping&) = delete;
    ShmMapping& operator=(const ShmMapping&) = delete;
    ShmMapping(ShmMapping&& other) noexcept;
    ShmMapping& operator=(ShmMapping&& other) noexcept;

    /**
     * @brief Opens or creates @p path, maps @p totalBytes with `MAP_SHARED`, and invokes
     *        @p initOrValidate while still holding the exclusive file lock.
     *
     * Automatically rolls back (unmaps and closes) if any step or @p initOrValidate fails.
     */
    bool openOrCreate(
        const std::string& path,
        std::size_t totalBytes,
        const InitOrValidateFn& initOrValidate);

    void reset() noexcept;

    [[nodiscard]] bool isValid() const noexcept { return m_mapped != nullptr && m_size != 0; }
    [[nodiscard]] std::byte* data() noexcept { return static_cast<std::byte*>(m_mapped); }
    [[nodiscard]] const std::byte* data() const noexcept { return static_cast<const std::byte*>(m_mapped); }
    [[nodiscard]] std::size_t size() const noexcept { return m_size; }

private:
    Common::Io::UniqueFd m_fd;
    void* m_mapped { nullptr };
    std::size_t m_size { 0 };
};

} // namespace Proxy::Backend::Shm
