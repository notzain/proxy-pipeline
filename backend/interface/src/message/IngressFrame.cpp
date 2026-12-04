#include "backend/message/IngressFrame.hpp"
#include "common/memory/BufferPool.hpp"
#include <algorithm>
#include <array>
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
    static const Lease::Ops kOwnedOps {
        [](void*, Settlement) noexcept { },
        [](void* raw) noexcept { delete static_cast<std::vector<std::byte>*>(raw); },
        nullptr
    };
    assign(bytes, Lease(owned, &kOwnedOps), format);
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
        m_backing = std::monostate { };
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

void IngressFrame::settleBatch(
    Common::Compat::span<const IngressFrame> frames,
    Common::Compat::span<const std::size_t> indices,
    Common::Compat::span<const Settlement> outcomes) noexcept
{
    const std::size_t settleCount = std::min(indices.size(), outcomes.size());
    constexpr std::size_t ReleaseBatchCap = 64;
    std::array<std::uint32_t, ReleaseBatchCap> pooledIndices { };
    std::size_t pooledCount = 0;
    Common::Memory::BufferPool* activePool = nullptr;

    std::array<void*, ReleaseBatchCap> leasedContexts { };
    std::array<Settlement, ReleaseBatchCap> leasedOutcomes { };
    std::size_t leasedCount = 0;
    const Lease::Ops* activeLeaseOps = nullptr;

    auto flushPooled = [&]() noexcept {
        if (pooledCount > 0 && activePool != nullptr) {
            activePool->releaseBatch(
                Common::Compat::span<const std::uint32_t>(pooledIndices.data(), pooledCount));
            pooledCount = 0;
            activePool = nullptr;
        }
    };

    auto flushLeased = [&]() noexcept {
        if (leasedCount > 0 && activeLeaseOps != nullptr && activeLeaseOps->batchSettler != nullptr) {
            activeLeaseOps->batchSettler(leasedContexts.data(), leasedOutcomes.data(), leasedCount);
            leasedCount = 0;
            activeLeaseOps = nullptr;
        }
    };

    for (std::size_t k = 0; k < settleCount; ++k) {
        const auto idx = indices[k];
        if (idx >= frames.size()) {
            continue;
        }
        auto& backing = frames[idx].m_backing;
        if (auto pooledRef = backing.get<PooledFrameBacking>()) {
            auto& pooled = pooledRef->get();
            if (pooled.pool != nullptr) {
                if (activePool != nullptr && (activePool != pooled.pool || pooledCount == ReleaseBatchCap)) {
                    flushPooled();
                }
                activePool = pooled.pool;
                pooledIndices[pooledCount++] = pooled.blockIndex;
                pooled.pool = nullptr;
                pooled.payload = { };
            }
            backing = std::monostate { };
            continue;
        }
        if (auto leasedRef = backing.get<LeasedFrameBacking>()) {
            const Lease::Ops* ops = nullptr;
            void* ctx = nullptr;
            if (leasedRef->get().lease.takeForBatchSettle(ops, ctx)) {
                if (activeLeaseOps != nullptr && (activeLeaseOps != ops || leasedCount == ReleaseBatchCap)) {
                    flushLeased();
                }
                activeLeaseOps = ops;
                leasedContexts[leasedCount] = ctx;
                leasedOutcomes[leasedCount] = outcomes[k];
                ++leasedCount;
                backing = std::monostate { };
                continue;
            }
        }
        frames[idx].settle(outcomes[k]);
    }
    flushPooled();
    flushLeased();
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
    auto view = (m_format == PayloadFormat::Raw)
        ? std::optional<MessageView>(MessageView(bytes))
        : MessageView::from(bytes);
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
