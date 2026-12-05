#include "core/io/PayloadFile.hpp"
#include <utility>

namespace Core::Io {

PayloadFile::PayloadFile(
    std::filesystem::path path,
    std::size_t size,
    void* cleanupCtx,
    CleanupFn cleanup) noexcept
    : m_path(std::move(path))
    , m_size(size)
    , m_cleanupCtx(cleanupCtx)
    , m_cleanup(cleanup)
{
}

PayloadFile::~PayloadFile() noexcept
{
    reset();
}

PayloadFile::PayloadFile(PayloadFile&& other) noexcept
    : m_path(std::move(other.m_path))
    , m_size(std::exchange(other.m_size, 0))
    , m_cleanupCtx(std::exchange(other.m_cleanupCtx, nullptr))
    , m_cleanup(std::exchange(other.m_cleanup, nullptr))
{
    other.m_path.clear();
}

PayloadFile& PayloadFile::operator=(PayloadFile&& other) noexcept
{
    if (this != &other) {
        reset();
        m_path = std::move(other.m_path);
        m_size = std::exchange(other.m_size, 0);
        m_cleanupCtx = std::exchange(other.m_cleanupCtx, nullptr);
        m_cleanup = std::exchange(other.m_cleanup, nullptr);
        other.m_path.clear();
    }
    return *this;
}

void PayloadFile::reset() noexcept
{
    if (m_cleanup != nullptr && !m_path.empty()) {
        m_cleanup(m_cleanupCtx, m_path);
    }
    m_path.clear();
    m_size = 0;
    m_cleanupCtx = nullptr;
    m_cleanup = nullptr;
}

} // namespace Core::Io
