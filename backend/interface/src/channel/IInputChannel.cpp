#include "backend/channel/IInputChannel.hpp"
#include <system_error>
#include <utility>

namespace Backend {

IInputChannel::IInputChannel(std::string name)
    : m_name(std::move(name))
{
}

IInputChannel::IInputChannel(const IInputChannel& other)
    : m_name(other.m_name)
    , m_ingressPaused(other.m_ingressPaused.load(std::memory_order_acquire))
{
}

IInputChannel& IInputChannel::operator=(const IInputChannel& other)
{
    if (this != &other) {
        m_name = other.m_name;
        m_ingressPaused.store(other.m_ingressPaused.load(std::memory_order_acquire), std::memory_order_release);
    }
    return *this;
}

IInputChannel::IInputChannel(IInputChannel&& other) noexcept
    : m_name(std::move(other.m_name))
    , m_ingressPaused(other.m_ingressPaused.load(std::memory_order_acquire))
{
}

IInputChannel& IInputChannel::operator=(IInputChannel&& other) noexcept
{
    if (this != &other) {
        m_name = std::move(other.m_name);
        m_ingressPaused.store(other.m_ingressPaused.load(std::memory_order_acquire), std::memory_order_release);
    }
    return *this;
}

std::string_view IInputChannel::name() const noexcept
{
    return m_name;
}

Common::Net::BytesResult IInputChannel::receiveFrame(IngressFrame& frame, Timeout timeout)
{
    frame.reset();
    Common::Net::BatchResult result = receiveBatch(Common::Compat::span<IngressFrame>(&frame, 1), timeout);
    if (result.isOk()) {
        return Common::Net::BytesResult::ok(frame.size());
    }
    return Common::Net::BytesResult::err(result.unwrapErr().cause);
}

void IInputChannel::pauseIngress() noexcept
{
    m_ingressPaused.store(true, std::memory_order_release);
}

void IInputChannel::resumeIngress() noexcept
{
    m_ingressPaused.store(false, std::memory_order_release);
}

bool IInputChannel::isIngressPaused() const noexcept
{
    return m_ingressPaused.load(std::memory_order_acquire);
}

} // namespace Backend
