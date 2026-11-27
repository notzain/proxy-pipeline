#include "backend/message/EnvelopeEncoder.hpp"
#include "EnvelopeHeaderInternal.hpp"
#include "backend/message/EnvelopeHeader.hpp"
#include "common/compat/Time.hpp"
#include <cstring>

namespace Backend {

namespace {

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

std::size_t EnvelopeEncoder::packInto(
    Common::Compat::span<std::byte> destination,
    ProtocolId protocol,
    Common::Compat::span<const std::byte> metadata,
    Common::Compat::span<const std::byte> payload,
    std::uint64_t timestampNs)
{
    if (!Detail::isEnvelopeSizeValid(metadata.size(), payload.size())) {
        return 0;
    }

    const std::size_t totalSize = sizeof(EnvelopeHeader) + metadata.size() + payload.size();
    if (destination.data() == nullptr || destination.size() < totalSize) {
        return 0;
    }

    const auto timestamp = (timestampNs != 0)
        ? Common::Compat::fromEpochNs(timestampNs)
        : Common::Compat::nowUtc();

    writeEnvelopeHeader(
        destination,
        protocol,
        static_cast<std::uint16_t>(metadata.size()),
        static_cast<std::uint64_t>(payload.size()),
        timestamp);

    copyEnvelopeSections(destination.data(), metadata, payload);
    return totalSize;
}

std::optional<std::vector<std::byte>> EnvelopeEncoder::pack(
    ProtocolId protocol,
    Common::Compat::span<const std::byte> metadata,
    Common::Compat::span<const std::byte> payload,
    std::uint64_t timestampNs)
{
    if (!Detail::isEnvelopeSizeValid(metadata.size(), payload.size())) {
        return std::nullopt;
    }

    const std::size_t totalSize = sizeof(EnvelopeHeader) + metadata.size() + payload.size();
    std::vector<std::byte> buffer(totalSize);
    if (packInto(buffer, protocol, metadata, payload, timestampNs) == 0) {
        return std::nullopt;
    }
    return buffer;
}

std::optional<std::vector<std::byte>> EnvelopeEncoder::packRaw(
    Common::Compat::span<const std::byte> payload,
    std::uint64_t timestampNs)
{
    return pack(RawProtocol, { }, payload, timestampNs);
}

std::optional<std::vector<std::byte>> EnvelopeEncoder::withPayload(
    const MessageView& view,
    Common::Compat::span<const std::byte> newPayload)
{
    const auto meta = view.metadata();
    if (!Detail::isEnvelopeSizeValid(meta.size(), newPayload.size())) {
        return std::nullopt;
    }

    const std::size_t totalSize = sizeof(EnvelopeHeader) + meta.size() + newPayload.size();
    std::vector<std::byte> buffer(totalSize);

    const std::size_t written = Detail::writeEnvelopeHeaderWithVersion(
        buffer,
        view.protocol(),
        static_cast<std::uint16_t>(meta.size()),
        static_cast<std::uint64_t>(newPayload.size()),
        Common::Compat::fromEpochNs(view.timestampNs()),
        view.version());
    if (written == 0) {
        return std::nullopt;
    }

    copyEnvelopeSections(buffer.data(), meta, newPayload);
    return buffer;
}

} // namespace Backend
