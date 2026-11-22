#include "backend/message/MessageView.hpp"
#include "EnvelopeHeaderInternal.hpp"
#include "backend/message/EnvelopeHeader.hpp"
#include <cstring>
#include <limits>

namespace Backend {

namespace {

    bool isFrameSizeValid(std::size_t metadataSize, std::size_t payloadSize) noexcept
    {
        if (metadataSize > std::numeric_limits<std::uint16_t>::max()
            || payloadSize > std::numeric_limits<std::uint32_t>::max()
            || metadataSize > MaxEnvelopeFrameBytes - sizeof(EnvelopeHeader)) {
            return false;
        }

        return payloadSize <= MaxEnvelopeFrameBytes - sizeof(EnvelopeHeader) - metadataSize;
    }

    void copyEnvelopeSections(
        std::byte* dst,
        Common::Compat::span<const std::byte> metadata,
        Common::Compat::span<const std::byte> payload) noexcept
    {
        if (!metadata.empty()) {
            std::memcpy(dst + sizeof(EnvelopeHeader), metadata.data(), metadata.size());
        }
        if (!payload.empty()) {
            std::memcpy(dst + sizeof(EnvelopeHeader) + metadata.size(), payload.data(), payload.size());
        }
    }

} // namespace

std::size_t MessageView::packInto(
    Common::Compat::span<std::byte> destination,
    ProtocolId protocol,
    Common::Compat::span<const std::byte> metadata,
    Common::Compat::span<const std::byte> payload,
    std::uint64_t timestampNs)
{
    if (!isFrameSizeValid(metadata.size(), payload.size())) {
        return 0;
    }

    const std::size_t totalSize = sizeof(EnvelopeHeader) + metadata.size() + payload.size();
    if (destination.data() == nullptr || destination.size() < totalSize) {
        return 0;
    }

    if (timestampNs != 0) {
        writeEnvelopeHeader(
            destination,
            protocol,
            static_cast<std::uint16_t>(metadata.size()),
            static_cast<std::uint32_t>(payload.size()),
            Common::Compat::fromEpochNs(timestampNs));
    } else {
        writeEnvelopeHeader(
            destination,
            protocol,
            static_cast<std::uint16_t>(metadata.size()),
            static_cast<std::uint32_t>(payload.size()),
            Common::Compat::nowUtc());
    }

    copyEnvelopeSections(destination.data(), metadata, payload);
    return totalSize;
}

std::optional<std::vector<std::byte>> MessageView::pack(
    ProtocolId protocol,
    Common::Compat::span<const std::byte> metadata,
    Common::Compat::span<const std::byte> payload,
    std::uint64_t timestampNs)
{
    if (!isFrameSizeValid(metadata.size(), payload.size())) {
        return std::nullopt;
    }

    const std::size_t totalSize = sizeof(EnvelopeHeader) + metadata.size() + payload.size();
    std::vector<std::byte> buffer(totalSize);
    if (packInto(buffer, protocol, metadata, payload, timestampNs) == 0) {
        return std::nullopt;
    }
    return buffer;
}

std::optional<std::vector<std::byte>> MessageView::packRaw(
    Common::Compat::span<const std::byte> payload,
    std::uint64_t timestampNs)
{
    return pack(RawProtocol, { }, payload, timestampNs);
}

std::optional<std::vector<std::byte>> MessageView::withPayload(
    const MessageView& view,
    Common::Compat::span<const std::byte> newPayload)
{
    const auto meta = view.metadata();
    if (!isFrameSizeValid(meta.size(), newPayload.size())) {
        return std::nullopt;
    }

    const std::size_t totalSize = sizeof(EnvelopeHeader) + meta.size() + newPayload.size();
    std::vector<std::byte> buffer(totalSize);

    const std::size_t written = Detail::writeEnvelopeHeaderWithVersion(
        buffer,
        view.protocol(),
        static_cast<std::uint16_t>(meta.size()),
        static_cast<std::uint32_t>(newPayload.size()),
        Common::Compat::fromEpochNs(view.timestampNs()),
        view.version());
    if (written == 0) {
        return std::nullopt;
    }

    copyEnvelopeSections(buffer.data(), meta, newPayload);
    return buffer;
}

MessageView MessageView::withPayload(Common::Compat::span<const std::byte> newPayload) const noexcept
{
    MessageView rebound(RawMessageView {
        .payload = newPayload,
        .metadata = metadata(),
        .timestampNs = timestampNs(),
        .protocol = protocol(),
        .version = version(),
    });
    rebound.m_lease = m_lease;
    return rebound;
}

std::optional<MessageView> MessageView::from(Common::Compat::span<const std::byte> buffer) noexcept
{
    auto env = EnvelopeView::from(buffer);
    if (!env) {
        return std::nullopt;
    }
    return MessageView(*env);
}

MessageView::MessageView(EnvelopeView envelope) noexcept
    : m_view(envelope)
{
}

MessageView::MessageView(RawMessageView raw) noexcept
    : m_view(raw)
{
}

MessageView::MessageView(
    Common::Compat::span<const std::byte> payload,
    Common::Compat::span<const std::byte> /*rawBuffer*/,
    std::uint64_t timestampNs,
    ProtocolId protocol,
    Common::Compat::span<const std::byte> metadata) noexcept
    : m_view(RawMessageView {
          .payload = payload,
          .metadata = metadata,
          .timestampNs = timestampNs,
          .protocol = protocol,
          .version = EnvelopeVersion,
      })
{
}

bool MessageView::isEnveloped() const noexcept
{
    return m_view.is<EnvelopeView>();
}

std::optional<EnvelopeView> MessageView::asEnvelope() const noexcept
{
    if (auto env = m_view.get<EnvelopeView>()) {
        return env->get();
    }
    return std::nullopt;
}

const MessageView::VariantType& MessageView::view() const noexcept
{
    return m_view;
}

Common::Compat::span<const std::byte> MessageView::payload() const noexcept
{
    return m_view.match(
        [](const EnvelopeView& env) { return env.payload(); },
        [](const RawMessageView& raw) { return raw.payload; });
}

Common::Compat::span<const std::byte> MessageView::rawBuffer() const noexcept
{
    return m_view.match(
        [](const EnvelopeView& env) { return env.frame(); },
        [](const RawMessageView& raw) { return raw.payload; });
}

Common::Compat::span<const std::byte> MessageView::metadata() const noexcept
{
    return m_view.match(
        [](const EnvelopeView& env) { return env.metadata(); },
        [](const RawMessageView& raw) { return raw.metadata; });
}

ProtocolId MessageView::protocol() const noexcept
{
    return m_view.match(
        [](const EnvelopeView& env) { return env.protocol(); },
        [](const RawMessageView& raw) { return raw.protocol; });
}

std::uint64_t MessageView::timestampNs() const noexcept
{
    return m_view.match(
        [](const EnvelopeView& env) { return env.timestampNs(); },
        [](const RawMessageView& raw) { return raw.timestampNs; });
}

std::uint8_t MessageView::version() const noexcept
{
    return m_view.match(
        [](const EnvelopeView& env) { return env.version(); },
        [](const RawMessageView& raw) { return raw.version; });
}

void MessageView::attachLease(Common::Memory::Borrow<Lease> lease) noexcept
{
    m_lease = lease;
}

Common::Memory::ObserverPtr<Lease> MessageView::token() const noexcept
{
    if (!m_lease || !m_lease->active()) {
        return { };
    }
    return m_lease;
}

} // namespace Backend
