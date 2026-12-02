#include "backend/channel/IOutputChannel.hpp"
#include "backend/message/EnvelopeEncoder.hpp"
#include "backend/message/EnvelopeHeader.hpp"
#include "backend/message/MessageView.hpp"
#include "common/memory/SmallSpanBuffer.hpp"
#include <algorithm>
#include <array>
#include <thread>
#include <utility>
#include <vector>

namespace Backend {

namespace {

    template <typename DispatchFn>
    ChannelSendStatus packAndDispatch(const MessageView& message, DispatchFn&& dispatchFn)
    {
        if (message.isEnveloped()) {
            return dispatchFn(message.rawBuffer());
        }

        // Stack-pack typical messages to avoid heap allocation, falling back to heap for jumbo frames.
        const std::size_t totalSize = sizeof(EnvelopeHeader) + message.metadata().size() + message.payload().size();
        constexpr std::size_t StackBufferBytes = 4096;
        if (totalSize <= StackBufferBytes) {
            std::array<std::byte, StackBufferBytes> stackBuf;
            const std::size_t written = EnvelopeEncoder::packInto(
                Common::Compat::span<std::byte>(stackBuf.data(), totalSize),
                message.protocol(),
                message.metadata(),
                message.payload(),
                message.timestampNs());
            if (written == 0) {
                return ChannelSendStatus::FatalError;
            }
            return dispatchFn(Common::Compat::span<const std::byte>(stackBuf.data(), written));
        }

        const auto packed = EnvelopeEncoder::pack(
            message.protocol(),
            message.metadata(),
            message.payload(),
            message.timestampNs());
        if (!packed) {
            return ChannelSendStatus::FatalError;
        }
        return dispatchFn(Common::Compat::span<const std::byte>(packed->data(), packed->size()));
    }

} // namespace

IOutputChannel::IOutputChannel(std::string name)
    : m_name(std::move(name))
{
}

std::string_view IOutputChannel::name() const noexcept
{
    return m_name;
}

void IOutputChannel::setBackpressureListener(BackpressureListener listener)
{
    m_backpressureListener = std::move(listener);
}

void IOutputChannel::notifyBackpressure(bool throttled) noexcept
{
    if (m_backpressureListener) {
        try {
            m_backpressureListener(throttled);
        } catch (...) {
        }
    }
}

ChannelSendStatus IOutputChannel::sendWithStatus(Common::Compat::span<const std::byte> message)
{
    return send(message) ? ChannelSendStatus::Success : ChannelSendStatus::QueueFull;
}

ChannelSendStatus IOutputChannel::sendWithStatus(const MessageView& message)
{
    return packAndDispatch(message, [this](Common::Compat::span<const std::byte> frame) {
        return sendWithStatus(frame);
    });
}

bool IOutputChannel::send(const MessageView& message)
{
    return packAndDispatch(message, [this](Common::Compat::span<const std::byte> frame) {
        return send(frame) ? ChannelSendStatus::Success : ChannelSendStatus::QueueFull;
    }) == ChannelSendStatus::Success;
}

std::size_t IOutputChannel::sendBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages)
{
    std::size_t count = 0;
    for (const auto& msg : messages) {
        if (send(msg)) {
            ++count;
        }
    }
    return count;
}

std::size_t IOutputChannel::sendBatch(Common::Compat::span<const MessageView> messages)
{
    if (messages.empty()) {
        return 0;
    }

    // Fast path: if all messages already have wire envelopes, extract their raw spans
    // to hit the transport's vectorized sendBatch() (e.g. sendmmsg) without per-item packing.
    bool allHaveWireEnvelope = true;
    for (const auto& msg : messages) {
        if (!msg.isEnveloped() || msg.token()) {
            allHaveWireEnvelope = false;
            break;
        }
    }

    if (allHaveWireEnvelope) {
        Common::Memory::SmallSpanBuffer spans(messages.size());
        for (std::size_t i = 0; i < messages.size(); ++i) {
            spans[i] = messages[i].rawBuffer();
        }
        return sendBatch(spans.span(messages.size()));
    }

    std::size_t count = 0;
    for (const auto& msg : messages) {
        if (send(msg)) {
            ++count;
        }
    }
    return count;
}

bool IOutputChannel::isReady() noexcept
{
    return true;
}

bool IOutputChannel::waitUntilReady(std::chrono::milliseconds timeout) noexcept
{
    if (isReady()) {
        return true;
    }
    if (timeout.count() <= 0) {
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    constexpr auto pollInterval = std::chrono::milliseconds(5);
    while (true) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return isReady();
        }
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
        std::this_thread::sleep_for(std::min(pollInterval, std::max(std::chrono::milliseconds(1), remaining)));
        if (isReady()) {
            return true;
        }
    }
}

} // namespace Backend
