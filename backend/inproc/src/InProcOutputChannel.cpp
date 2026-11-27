#include "InProcOutputChannel.hpp"
#include "backend/message/EnvelopeHeader.hpp"
#include "backend/message/MessageView.hpp"
#include "common/memory/BufferPool.hpp"

namespace Proxy::Backend::InProc {

InProcOutputChannel::InProcOutputChannel(std::string name, std::shared_ptr<InProcRing> ring)
    : ::Backend::IOutputChannel(std::move(name))
    , m_ring(std::move(ring))
{
}

InProcOutputChannel::~InProcOutputChannel() = default;

bool InProcOutputChannel::send(Common::Compat::span<const std::byte> message)
{
    if (!m_ring) {
        return false;
    }
    return m_ring->push(message);
}

bool InProcOutputChannel::send(const ::Backend::MessageView& message)
{
    if (message.isEnveloped()) {
        return send(message.rawBuffer());
    }
    const std::size_t envelopeBytes = sizeof(::Backend::EnvelopeHeader) + message.metadata().size() + message.payload().size();
    if (envelopeBytes <= Common::Memory::BufferPool::DefaultBlockSize) {
        return ::Backend::IOutputChannel::send(message);
    }
    return send(message.payload());
}

::Backend::ChannelSendStatus InProcOutputChannel::sendWithStatus(const ::Backend::MessageView& message)
{
    return send(message) ? ::Backend::ChannelSendStatus::Success : ::Backend::ChannelSendStatus::QueueFull;
}

std::size_t InProcOutputChannel::sendBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages)
{
    if (!m_ring || messages.empty()) {
        return 0;
    }
    return m_ring->pushBatch(messages);
}

} // namespace Proxy::Backend::InProc
