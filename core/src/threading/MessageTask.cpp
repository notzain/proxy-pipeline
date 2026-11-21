#include "core/threading/MessageTask.hpp"
#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>

namespace Core::Threading {

void MessageTask::setChannelName(std::string_view name) noexcept
{
    if (channelName() == name) {
        return;
    }
    const std::size_t copyLen = std::min(name.size(), InlineNameCapacity - 1);
    if (copyLen > 0) {
        std::memcpy(m_inlineName.data(), name.data(), copyLen);
    }
    m_inlineName[copyLen] = '\0';
    m_inlineNameLen = static_cast<std::uint8_t>(copyLen);
}

void MessageTask::assign(std::string_view name, Common::Compat::span<const std::byte> data)
{
    setChannelName(name);
    m_spillBuffer = std::monostate { };
    m_leasedView = { };
    m_leased = false;
    m_leasedFormat = Backend::PayloadFormat::Raw;
    m_parsedEnvelope.reset();
    if (data.size() <= SmallBufferSize) {
        m_inlineSize = data.size();
        std::memcpy(m_inlineBuffer.data(), data.data(), m_inlineSize);
    } else {
        m_inlineSize = 0;
        m_spillBuffer = std::vector<std::byte>(data.begin(), data.end());
    }
}

void MessageTask::assignSlice(std::string_view name, Common::Memory::BufferSlice slice, std::size_t size)
{
    setChannelName(name);
    m_inlineSize = 0;
    m_leasedView = { };
    m_leased = false;
    m_leasedFormat = Backend::PayloadFormat::Raw;
    m_parsedEnvelope.reset();
    slice.resize(size);
    m_spillBuffer = std::move(slice);
}

void MessageTask::assignLeased(
    std::string_view name,
    Common::Compat::span<const std::byte> view,
    Backend::Lease owner,
    Backend::PayloadFormat format) noexcept
{
    setChannelName(name);
    m_inlineSize = 0;
    m_spillBuffer = std::monostate { };
    m_lease = std::move(owner);
    m_leasedView = view;
    m_leased = true;
    m_leasedFormat = format;
    m_parsedEnvelope.reset();
}

void MessageTask::assignFromSlot(
    std::string_view name,
    Backend::BufferSlot& slot,
    const std::optional<Backend::MessageView>& preParsed)
{
    if (slot.isLeased()) {
        assignLeased(name, slot.filledSpan(), std::move(slot.lease), slot.format());
        if (preParsed.has_value()) {
            setParsedEnvelope(*preParsed);
        }
        return;
    }

    setLease(std::move(slot.lease));
    const std::size_t pktSize = slot.size;
    if (slot.hasSlice()) {
        auto slice = slot.takeSlice();
        if (pktSize > SmallBufferSize) {
            assignSlice(name, std::move(slice), pktSize);
        } else {
            assign(name, slice.span().subspan(0, pktSize));
        }
    } else {
        assign(name, slot.filledSpan());
    }

    if (preParsed.has_value()) {
        setParsedEnvelope(*preParsed);
    }
}

MessageTask::MessageTask(std::string name, Common::Compat::span<const std::byte> data)
{
    setChannelName(name);
    if (data.size() <= SmallBufferSize) {
        m_inlineSize = data.size();
        std::memcpy(m_inlineBuffer.data(), data.data(), m_inlineSize);
    } else {
        m_inlineSize = 0;
        m_spillBuffer = std::vector<std::byte>(data.begin(), data.end());
    }
}

MessageTask::MessageTask(MessageTask&& other) noexcept
    : m_inlineNameLen(other.m_inlineNameLen)
    , m_inlineSize(other.m_inlineSize)
    , m_spillBuffer(std::move(other.m_spillBuffer))
    , m_leasedView(std::exchange(other.m_leasedView, { }))
    , m_leased(std::exchange(other.m_leased, false))
    , m_leasedFormat(other.m_leasedFormat)
    , m_parsedEnvelope(std::exchange(other.m_parsedEnvelope, std::nullopt))
    , m_lease(std::move(other.m_lease))
{
    if (m_inlineNameLen > 0) {
        std::memcpy(m_inlineName.data(), other.m_inlineName.data(), m_inlineNameLen);
        m_inlineName[m_inlineNameLen] = '\0';
    }
    if (m_inlineSize > 0) {
        std::memcpy(m_inlineBuffer.data(), other.m_inlineBuffer.data(), m_inlineSize);
    }
}

MessageTask& MessageTask::operator=(MessageTask&& other) noexcept
{
    if (this != &other) {
        m_inlineNameLen = other.m_inlineNameLen;
        if (m_inlineNameLen > 0) {
            std::memcpy(m_inlineName.data(), other.m_inlineName.data(), m_inlineNameLen);
        }
        m_inlineName[m_inlineNameLen] = '\0';
        m_inlineSize = other.m_inlineSize;
        m_spillBuffer = std::move(other.m_spillBuffer);
        m_leasedView = std::exchange(other.m_leasedView, { });
        m_leased = std::exchange(other.m_leased, false);
        m_leasedFormat = other.m_leasedFormat;
        m_parsedEnvelope = std::exchange(other.m_parsedEnvelope, std::nullopt);
        m_lease = std::move(other.m_lease);
        if (m_inlineSize > 0) {
            std::memcpy(m_inlineBuffer.data(), other.m_inlineBuffer.data(), m_inlineSize);
        }
    }
    return *this;
}

std::string_view MessageTask::channelName() const noexcept
{
    return std::string_view(m_inlineName.data(), m_inlineNameLen);
}

Common::Compat::span<const std::byte> MessageTask::payload() const noexcept
{
    if (m_leased) {
        return m_leasedView;
    }
    if (m_inlineSize > 0) {
        return Common::Compat::span<const std::byte>(m_inlineBuffer.data(), m_inlineSize);
    }
    if (Common::Memory::hasData(m_spillBuffer)) {
        return Common::Memory::spanOf(m_spillBuffer);
    }
    return { };
}

Backend::PayloadFormat MessageTask::format() const noexcept
{
    return m_leased ? m_leasedFormat : Backend::PayloadFormat::Enveloped;
}

void MessageTask::setParsedEnvelope(const Backend::MessageView& parsed) noexcept
{
    m_parsedEnvelope = ParsedEnvelopeMeta {
        .version = parsed.version(),
        .protocol = parsed.protocol(),
        .metadataLength = static_cast<std::uint16_t>(parsed.metadata().size()),
        .payloadLength = static_cast<std::uint32_t>(parsed.payload().size()),
        .timestampNs = parsed.timestampNs()
    };
}

std::optional<Backend::MessageView> MessageTask::parsedView() const noexcept
{
    if (!m_parsedEnvelope.has_value()) {
        return std::nullopt;
    }
    const auto& meta = *m_parsedEnvelope;
    const auto buf = payload();
    const std::size_t expectedSize = sizeof(Backend::EnvelopeHeader)
        + static_cast<std::size_t>(meta.metadataLength)
        + static_cast<std::size_t>(meta.payloadLength);
    if (buf.size() != expectedSize) {
        return std::nullopt;
    }
    const std::byte* base = buf.data() + sizeof(Backend::EnvelopeHeader);
    auto metaSpan = Common::Compat::span<const std::byte>(base, meta.metadataLength);
    auto payloadSpan = Common::Compat::span<const std::byte>(base + meta.metadataLength, meta.payloadLength);
    return Backend::MessageView(buf, metaSpan, payloadSpan, meta.protocol, meta.timestampNs, meta.version);
}

void MessageTask::setLease(Backend::Lease lease) noexcept
{
    m_lease = std::move(lease);
}

Backend::Lease& MessageTask::lease() const noexcept
{
    return m_lease;
}

} // namespace Core::Threading
