#include "InProcInputChannel.hpp"
#include <utility>

namespace Proxy::Backend::InProc {

InProcInputChannel::InProcInputChannel(std::string name, std::shared_ptr<InProcRing> ring)
    : ::Backend::IInputChannel(std::move(name))
    , m_ring(std::move(ring))
{
}

InProcInputChannel::~InProcInputChannel() = default;

Common::Net::BatchResult InProcInputChannel::receiveBatch(
    Common::Compat::span<::Backend::IngressFrame> frames,
    Timeout timeout)
{
    if (!m_ring) {
        return Common::Net::BatchResult::err({ 0, Common::Net::ReceiveClosed { } });
    }

    if (frames.empty()) {
        return Common::Net::BatchResult::ok(0);
    }

    const std::size_t count = m_ring->drain(frames, timeout);
    if (count > 0) {
        return Common::Net::BatchResult::ok(count);
    }

    return Common::Net::BatchResult::err({ 0, Common::Net::ReceiveTimeout { } });
}

} // namespace Proxy::Backend::InProc
