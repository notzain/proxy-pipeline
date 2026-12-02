#include "backend/IBackend.hpp"
#include "backend/channel/ChannelRegistry.hpp"
#include <utility>

namespace Backend {

IBackend::IBackend()
    : m_channelRegistry(std::make_unique<ChannelRegistry>(*this))
{
}

IBackend::~IBackend() = default;

ChannelRegistry& IBackend::channels() noexcept
{
    return *m_channelRegistry;
}

const ChannelRegistry& IBackend::channels() const noexcept
{
    return *m_channelRegistry;
}

Common::Memory::ObserverPtr<IMessageObserver> IBackend::messageObserver() noexcept
{
    return nullptr;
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
