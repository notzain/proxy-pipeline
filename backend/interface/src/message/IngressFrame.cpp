#include "backend/message/IngressFrame.hpp"
#include <utility>

namespace Backend {

void IngressFrame::reset() noexcept
{
    m_payload = { };
    m_lease.release();
    m_format = PayloadFormat::Enveloped;
    m_channelIdx = 0;
}

void IngressFrame::assign(
    Common::Compat::span<const std::byte> bytes,
    Lease owner,
    PayloadFormat format) noexcept
{
    m_payload = bytes;
    m_lease = std::move(owner);
    m_format = format;
}

Common::Compat::span<const std::byte> IngressFrame::payload() const noexcept
{
    return m_payload;
}

std::size_t IngressFrame::size() const noexcept
{
    return m_payload.size();
}

bool IngressFrame::empty() const noexcept
{
    return m_payload.empty();
}

PayloadFormat IngressFrame::format() const noexcept
{
    return m_format;
}

Lease& IngressFrame::lease() const noexcept
{
    return m_lease;
}

bool IngressFrame::hasLease() const noexcept
{
    return m_lease.active();
}

void IngressFrame::setChannelIndex(std::uint16_t channelIdx) noexcept
{
    m_channelIdx = channelIdx;
}

std::uint16_t IngressFrame::channelIndex() const noexcept
{
    return m_channelIdx;
}

std::optional<MessageView> IngressFrame::resolveMessageView() const noexcept
{
    if (m_format == PayloadFormat::Raw) {
        return MessageView(m_payload);
    }
    return MessageView::from(m_payload);
}

} // namespace Backend
