#include "backend/memory/BufferSlot.hpp"
#include <utility>

namespace Backend {

BufferSlot::BufferSlot(Common::Compat::span<std::byte> target, std::size_t filled) noexcept
    : buffer(target)
    , size(filled)
{
}

void BufferSlot::reset() noexcept
{
    buffer = { };
    size = 0;
    lease.release();
    m_slice.reset();
    m_leasedView = { };
    m_leased = false;
    m_leasedFormat = PayloadFormat::Raw;
}

void BufferSlot::bindScratch(Common::Compat::span<std::byte> target) noexcept
{
    reset();
    buffer = target;
}

void BufferSlot::bindSlice(Common::Memory::BufferSlice slice) noexcept
{
    reset();
    m_slice = std::move(slice);
    buffer = m_slice->span();
}

void BufferSlot::prepareForLease() noexcept
{
    reset();
}

bool BufferSlot::wantsLease() const noexcept
{
    return buffer.empty() && !m_leased;
}

bool BufferSlot::hasSlice() const noexcept
{
    return m_slice.has_value();
}

Common::Memory::BufferSlice BufferSlot::takeSlice() noexcept
{
    auto slice = std::move(*m_slice);
    m_slice.reset();
    buffer = { };
    slice.resize(size);
    return slice;
}

void BufferSlot::assignLeased(
    Common::Compat::span<const std::byte> view,
    Lease owner,
    PayloadFormat format) noexcept
{
    m_slice.reset();
    buffer = { };
    lease = std::move(owner);
    m_leasedView = view;
    m_leased = true;
    m_leasedFormat = format;
    size = view.size();
}

bool BufferSlot::isLeased() const noexcept
{
    return m_leased;
}

PayloadFormat BufferSlot::format() const noexcept
{
    return m_leased ? m_leasedFormat : PayloadFormat::Enveloped;
}

Common::Compat::span<const std::byte> BufferSlot::filledSpan() const noexcept
{
    if (m_leased) {
        return m_leasedView;
    }
    return buffer.subspan(0, size);
}

} // namespace Backend
