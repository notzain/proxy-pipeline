#include "backend/message/IngressFrame.hpp"
#include "common/memory/BufferPool.hpp"
#include <utility>

namespace Backend {

PooledFrameBacking::PooledFrameBacking(
    Common::Compat::span<const std::byte> bytes,
    Common::Memory::BufferPool& ownerPool,
    std::uint32_t index) noexcept
    : payload(bytes)
    , pool(&ownerPool)
    , blockIndex(index)
{
}

PooledFrameBacking::PooledFrameBacking(PooledFrameBacking&& other) noexcept
    : payload(other.payload)
    , pool(std::exchange(other.pool, nullptr))
    , blockIndex(other.blockIndex)
{
    other.payload = { };
}

PooledFrameBacking& PooledFrameBacking::operator=(PooledFrameBacking&& other) noexcept
{
    if (this != &other) {
        release();
        payload = other.payload;
        pool = std::exchange(other.pool, nullptr);
        blockIndex = other.blockIndex;
        other.payload = { };
    }
    return *this;
}

PooledFrameBacking::~PooledFrameBacking() noexcept
{
    release();
}

void PooledFrameBacking::release() noexcept
{
    if (pool != nullptr) {
        pool->release(blockIndex);
        pool = nullptr;
        payload = { };
    }
}

IngressFrame::IngressFrame() noexcept = default;
IngressFrame::IngressFrame(IngressFrame&&) noexcept = default;
IngressFrame& IngressFrame::operator=(IngressFrame&&) noexcept = default;
IngressFrame::~IngressFrame() noexcept = default;

void IngressFrame::reset() noexcept
{
    m_backing = std::monostate { };
    m_format = PayloadFormat::Enveloped;
    m_channelIdx = 0;
}

void IngressFrame::assign(
    Common::Compat::span<const std::byte> bytes,
    Lease owner,
    PayloadFormat format) noexcept
{
    m_backing = LeasedFrameBacking { bytes, std::move(owner) };
    m_format = format;
}

void IngressFrame::assign(
    Common::Compat::span<const std::byte> bytes,
    Common::Memory::BufferPool& pool,
    std::uint32_t blockIndex,
    PayloadFormat format) noexcept
{
    m_backing = PooledFrameBacking(bytes, pool, blockIndex);
    m_format = format;
}

void IngressFrame::assign(
    Common::Io::MappedFile file,
    Lease owner,
    PayloadFormat format) noexcept
{
    m_backing = MappedFileFrameBacking { std::move(file), std::move(owner) };
    m_format = format;
}

bool IngressFrame::assignOwned(
    std::vector<std::byte>&& payload,
    PayloadFormat format) noexcept
{
    auto* owned = new (std::nothrow) std::vector<std::byte>(std::move(payload));
    if (!owned) {
        return false;
    }
    const Common::Compat::span<const std::byte> bytes(owned->data(), owned->size());
    auto settler = [](void*, Settlement) noexcept { };
    auto deleter = [](void* raw) noexcept {
        delete static_cast<std::vector<std::byte>*>(raw);
    };
    assign(bytes, Lease(owned, settler, deleter), format);
    return true;
}

void IngressFrame::settle(Settlement outcome) const noexcept
{
    if (m_backing.is<PooledFrameBacking>()) {
        m_backing = std::monostate { };
        return;
    }
    if (auto leased = m_backing.get<LeasedFrameBacking>()) {
        leased->get().lease.settle(outcome);
        return;
    }
    if (auto mapped = m_backing.get<MappedFileFrameBacking>()) {
        mapped->get().lease.settle(outcome);
        m_backing = std::monostate { };
    }
}

void IngressFrame::ack() const noexcept
{
    settle(Settlement::Ack);
}

void IngressFrame::reject() const noexcept
{
    settle(Settlement::Reject);
}

Common::Compat::span<const std::byte> IngressFrame::payload() const noexcept
{
    if (auto pooled = m_backing.get<PooledFrameBacking>()) {
        return pooled->get().payload;
    }
    if (auto leased = m_backing.get<LeasedFrameBacking>()) {
        return leased->get().payload;
    }
    if (auto mapped = m_backing.get<MappedFileFrameBacking>()) {
        return mapped->get().file.span();
    }
    return { };
}

std::size_t IngressFrame::size() const noexcept
{
    return payload().size();
}

bool IngressFrame::empty() const noexcept
{
    return payload().empty();
}

PayloadFormat IngressFrame::format() const noexcept
{
    return m_format;
}

bool IngressFrame::isActive() const noexcept
{
    if (auto pooled = m_backing.get<PooledFrameBacking>()) {
        return pooled->get().pool != nullptr;
    }
    if (auto leased = m_backing.get<LeasedFrameBacking>()) {
        return leased->get().lease.active();
    }
    if (auto mapped = m_backing.get<MappedFileFrameBacking>()) {
        return mapped->get().file.size() > 0;
    }
    return false;
}

FrameBacking& IngressFrame::backing() const noexcept
{
    return m_backing;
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
    const auto bytes = payload();
    std::optional<MessageView> view;
    if (m_format == PayloadFormat::Raw) {
        view.emplace(bytes);
    } else if (m_backing.is<MappedFileFrameBacking>() || m_backing.is<LeasedFrameBacking>()) {
        auto env = EnvelopeView::fromUnbounded(bytes);
        if (env) {
            view.emplace(*env);
        }
    } else {
        view = MessageView::from(bytes);
    }
    if (view) {
        if (auto leased = m_backing.get<LeasedFrameBacking>()) {
            view->attachLease(leased->get().lease);
        } else if (auto mapped = m_backing.get<MappedFileFrameBacking>()) {
            view->attachLease(mapped->get().lease);
        }
    }
    return view;
}

} // namespace Backend
