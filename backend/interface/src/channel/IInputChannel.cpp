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

Common::Net::BatchResult IInputChannel::receiveBatch(
    Common::Compat::span<IngressFrame> frames,
    Timeout timeout)
{
    if (frames.empty()) {
        return Common::Net::BatchResult::err({ 0, Common::Net::ReceiveFailure { std::make_error_code(std::errc::invalid_argument) } });
    }

    Common::Net::BytesResult firstResult = receiveFrame(frames[0], timeout);
    if (!firstResult.isOk()) {
        return Common::Net::BatchResult::err({ 0, firstResult.unwrapErr() });
    }
    std::size_t count = 1;

    constexpr Timeout zeroTimeout { 0 };
    while (count < frames.size()) {
        Common::Net::BytesResult nextResult = receiveFrame(frames[count], zeroTimeout);
        if (!nextResult.isOk()) {
            if (!nextResult.unwrapErr().is<Common::Net::ReceiveTimeout>()) {
                return Common::Net::BatchResult::err({ count, nextResult.unwrapErr() });
            }
            break;
        }
        ++count;
    }
    return Common::Net::BatchResult::ok(count);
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
