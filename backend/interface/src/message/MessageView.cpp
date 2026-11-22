#include "backend/message/MessageView.hpp"

namespace Backend {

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
