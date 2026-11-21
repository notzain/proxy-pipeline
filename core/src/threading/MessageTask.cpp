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
    m_hasParsedEnvelope = false;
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
    m_hasParsedEnvelope = false;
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
    m_hasParsedEnvelope = false;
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
    , m_hasParsedEnvelope(std::exchange(other.m_hasParsedEnvelope, false))
    , m_parsedVersion(other.m_parsedVersion)
    , m_parsedProtocol(other.m_parsedProtocol)
    , m_parsedMetaLen(other.m_parsedMetaLen)
    , m_parsedPayloadLen(other.m_parsedPayloadLen)
    , m_parsedTimestampNs(other.m_parsedTimestampNs)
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
        m_hasParsedEnvelope = std::exchange(other.m_hasParsedEnvelope, false);
        m_parsedVersion = other.m_parsedVersion;
        m_parsedProtocol = other.m_parsedProtocol;
        m_parsedMetaLen = other.m_parsedMetaLen;
        m_parsedPayloadLen = other.m_parsedPayloadLen;
        m_parsedTimestampNs = other.m_parsedTimestampNs;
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
    m_hasParsedEnvelope = true;
    m_parsedVersion = parsed.version();
    m_parsedProtocol = parsed.protocol();
    m_parsedMetaLen = static_cast<std::uint16_t>(parsed.metadata().size());
    m_parsedPayloadLen = static_cast<std::uint32_t>(parsed.payload().size());
    m_parsedTimestampNs = parsed.timestampNs();
}

std::optional<Backend::MessageView> MessageTask::parsedView() const noexcept
{
    if (!m_hasParsedEnvelope) {
        return std::nullopt;
    }
    const auto buf = payload();
    const std::size_t expectedSize = sizeof(Backend::EnvelopeHeader)
        + static_cast<std::size_t>(m_parsedMetaLen)
        + static_cast<std::size_t>(m_parsedPayloadLen);
    if (buf.size() != expectedSize) {
        return std::nullopt;
    }
    const std::byte* base = buf.data() + sizeof(Backend::EnvelopeHeader);
    auto metaSpan = Common::Compat::span<const std::byte>(base, m_parsedMetaLen);
    auto payloadSpan = Common::Compat::span<const std::byte>(base + m_parsedMetaLen, m_parsedPayloadLen);
    return Backend::MessageView(buf, metaSpan, payloadSpan, m_parsedProtocol, m_parsedTimestampNs, m_parsedVersion);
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
