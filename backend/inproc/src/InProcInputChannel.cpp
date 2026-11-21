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

Common::Net::BytesResult InProcInputChannel::receiveFrame(::Backend::IngressFrame& frame, Timeout)
{
    frame.reset();
    if (!m_ring) {
        return Common::Net::BytesResult::err(Common::Net::ReceiveClosed { });
    }

    if (m_poolWindow.prepare(1) == 0) {
        return Common::Net::BytesResult::err(Common::Net::ReceiveTimeout { });
    }
    auto& staged = m_poolWindow[0];

    std::size_t copiedBytes = 0;
    bool found = false;
    bool oversized = false;

    std::size_t drained = m_ring->drain(1, [&](Common::Compat::span<const std::vector<std::byte>> slice) {
        if (!slice.empty()) {
            const auto& msg = slice[0];
            if (msg.size() > staged.writable.size() || msg.size() > ::Backend::MaxEnvelopeFrameBytes) {
                oversized = true;
                found = true;
                return;
            }
            copiedBytes = std::min(staged.writable.size(), msg.size());
            std::memcpy(staged.writable.data(), msg.data(), copiedBytes);
            found = true;
        }
    });

    if (drained > 0 && found) {
        if (oversized) {
            return Common::Net::BytesResult::err(
                Common::Net::ReceiveFailure { std::make_error_code(std::errc::message_size) });
        }
        frame.assign(staged.writable.subspan(0, copiedBytes), std::move(staged.lease), ::Backend::PayloadFormat::Enveloped);
        m_poolWindow.consumeFirst(1);
        return Common::Net::BytesResult::ok(copiedBytes);
    }

    return Common::Net::BytesResult::err(Common::Net::ReceiveTimeout { });
}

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
                frames[i].reset();
                oversized = true;
                ++count;
                continue;
            }
            const std::size_t toCopy = msg.size();
            std::memcpy(m_poolWindow[validCount].writable.data(), msg.data(), toCopy);
            frames[i].assign(
                m_poolWindow[validCount].writable.subspan(0, toCopy),
                std::move(m_poolWindow[validCount].lease),
                ::Backend::PayloadFormat::Enveloped);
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
