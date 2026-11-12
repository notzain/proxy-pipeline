#include "backend/IBackend.hpp"
#include "backend/channel/ChannelRegistry.hpp"
#include <utility>

namespace Backend {

IBackend::IBackend()
    : m_channelRegistry(std::make_unique<ChannelRegistry>(*this))
{
}

IBackend::~IBackend() = default;
IBackend::IBackend(IBackend&&) noexcept = default;
IBackend& IBackend::operator=(IBackend&&) noexcept = default;

ChannelRegistry& IBackend::channels() noexcept
{
    return *m_channelRegistry;
}

const ChannelRegistry& IBackend::channels() const noexcept
{
    return *m_channelRegistry;
}

bool IBackend::tracksMessageResults() const noexcept
{
    return false;
}

void IBackend::onMessageResult(
    std::string_view,
    Common::Compat::span<const std::byte>,
    const MessageResult&)
{
}

void IBackend::onHandlerStarted()
{
}

void IBackend::setBufferPool(std::shared_ptr<Common::Memory::BufferPool> pool) noexcept
{
    m_bufferPool = std::move(pool);
}

std::shared_ptr<Common::Memory::BufferPool> IBackend::bufferPool() const
{
    if (!m_bufferPool) {
        m_bufferPool = std::make_shared<Common::Memory::BufferPool>();
    }
    return m_bufferPool;
}

} // namespace Backend
