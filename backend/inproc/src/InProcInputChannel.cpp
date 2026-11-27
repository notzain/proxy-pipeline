#include "InProcInputChannel.hpp"
#include "backend/message/EnvelopeHeader.hpp"
#include <algorithm>
#include <cstring>
#include <utility>

namespace Proxy::Backend::InProc {

InProcInputChannel::InProcInputChannel(
    std::string name,
    std::shared_ptr<InProcRing> ring,
    std::shared_ptr<Common::Memory::BufferPool> pool)
    : ::Backend::IInputChannel(std::move(name))
    , m_ring(std::move(ring))
    , m_poolWindow(std::move(pool))
{
}

InProcInputChannel::~InProcInputChannel() = default;

Common::Net::BatchResult InProcInputChannel::receiveBatch(
    Common::Compat::span<::Backend::IngressFrame> frames,
    Timeout)
{
    if (!m_ring) {
        return Common::Net::BatchResult::err({ 0, Common::Net::ReceiveClosed { } });
    }

    if (frames.empty()) {
        return Common::Net::BatchResult::ok(0);
    }

    for (auto& frame : frames) {
        frame.reset();
    }

    const std::size_t batchSize = m_poolWindow.prepare(frames.size());
    if (batchSize == 0) {
        return Common::Net::BatchResult::err({ 0, Common::Net::ReceiveTimeout { } });
    }

    std::size_t count = 0;
    std::size_t validCount = 0;
    bool oversized = false;
    m_ring->drain(batchSize, [&](Common::Compat::span<const std::vector<std::byte>> slice) {
        for (std::size_t i = 0; i < slice.size() && i < batchSize; ++i) {
            const auto& msg = slice[i];
            if (msg.size() > m_poolWindow[validCount].writable.size() || msg.size() > ::Backend::MaxEnvelopeFrameBytes) {
                if (!frames[i].assignOwned(std::vector<std::byte>(msg), ::Backend::PayloadFormat::Raw)) {
                    frames[i].reset();
                    oversized = true;
                }
                ++count;
                continue;
            }
            const std::size_t toCopy = msg.size();
            std::memcpy(m_poolWindow[validCount].writable.data(), msg.data(), toCopy);
            m_poolWindow.assignFrame(validCount, frames[i], toCopy, ::Backend::PayloadFormat::Enveloped);
            ++validCount;
            ++count;
        }
    });
    m_poolWindow.consumeFirst(validCount);

    if (count > 0) {
        if (oversized) {
            return Common::Net::BatchResult::err(
                { count, Common::Net::ReceiveFailure { std::make_error_code(std::errc::message_size) } });
        }
        return Common::Net::BatchResult::ok(count);
    }

    return Common::Net::BatchResult::err({ 0, Common::Net::ReceiveTimeout { } });
}

} // namespace Proxy::Backend::InProc
