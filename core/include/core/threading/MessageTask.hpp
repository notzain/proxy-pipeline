#pragma once

#include "backend/memory/BufferSlot.hpp"
#include "backend/memory/Lease.hpp"
#include "backend/message/MessageView.hpp"
#include "backend/message/PayloadFormat.hpp"
#include "common/compat/Span.hpp"
#include "common/memory/BufferSlice.hpp"
#include "common/memory/DynamicBuffer.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace Core::Threading {

/**
 * @brief Cached wire-envelope header metadata parsed at ingress so worker threads can reconstruct
 *        a `Backend::MessageView` without re-parsing the 16-byte header.
 */
struct ParsedEnvelopeMeta {
    std::uint8_t version { Backend::EnvelopeVersion };
    Backend::ProtocolId protocol { Backend::RawProtocol };
    std::uint16_t metadataLength { 0 };
    std::uint32_t payloadLength { 0 };
    std::uint64_t timestampNs { 0 };
};

/**
 * @brief Representation of a message task passed to background thread pool workers.
 *
 * Utilizes small buffer optimization (SBO) with a cache-friendly inline buffer (256 bytes)
 * for small frames, while larger payloads use a zero-copy pooled BufferSlice or heap fallback
 * held in a DynamicBuffer variant, or an externally owned leased view.
 */
class MessageTask {
public:
    static constexpr std::size_t SmallBufferSize = 256;
    static constexpr std::size_t InlineNameCapacity = 64;

    MessageTask() = default;

    /**
     * @brief Assigns channel name and payload, using inline buffer if size <= SmallBufferSize.
     */
    void assign(std::string_view name, Common::Compat::span<const std::byte> data);

    /**
     * @brief Assigns a zero-copy pooled slice directly without heap allocation.
     */
    void assignSlice(std::string_view name, Common::Memory::BufferSlice slice, std::size_t size);

    /**
     * @brief Assigns a leased payload: an externally owned read-only view together with the Lease owning it.
     *
     * Binding both in one call guarantees the view can never outlive (or be detached from) its owner.
     */
    void assignLeased(
        std::string_view name,
        Common::Compat::span<const std::byte> view,
        Backend::Lease owner,
        Backend::PayloadFormat format = Backend::PayloadFormat::Raw) noexcept;

    /**
     * @brief Populates this task directly by moving payload ownership, lease, and format out of @p slot.
     *
     * Automatically selects the optimal storage representation:
     * - If `slot.isLeased()`: zero-copy leased view + lease + format.
     * - If `slot.hasSlice()`: moves the `BufferSlice` directly for payloads > `SmallBufferSize`, or copies into SBO
     *   for small payloads so the 64 KB pool block is returned to the pool immediately.
     * - Otherwise: copies from `slot.filledSpan()`.
     */
    void assignFromSlot(
        std::string_view name,
        Backend::BufferSlot& slot,
        const std::optional<Backend::MessageView>& preParsed = std::nullopt);

    /**
     * @brief Constructs task with channel name and payload.
     */
    MessageTask(std::string name, Common::Compat::span<const std::byte> data);

    MessageTask(MessageTask&& other) noexcept;
    MessageTask& operator=(MessageTask&& other) noexcept;

    MessageTask(const MessageTask&) = delete;
    MessageTask& operator=(const MessageTask&) = delete;
    ~MessageTask() = default;

    /**
     * @brief Returns the channel name associated with the message.
     */
    [[nodiscard]] std::string_view channelName() const noexcept;

    /**
     * @brief Returns a non-owning span over the task payload data.
     */
    [[nodiscard]] Common::Compat::span<const std::byte> payload() const noexcept;

    /**
     * @brief Returns how payload() must be interpreted (`Raw` or `Enveloped`).
     */
    [[nodiscard]] Backend::PayloadFormat format() const noexcept;

    /**
     * @brief Caches pre-parsed envelope header fields (protocol, metadataLength, payloadLength, timestampNs, version)
     *        when validated at ingress so worker threads can construct MessageView without re-parsing the header.
     */
    void setParsedEnvelope(const Backend::MessageView& parsed) noexcept;

    /**
     * @brief Reconstructs the pre-parsed MessageView pointing into this task's current payload buffer, if cached.
     */
    [[nodiscard]] std::optional<Backend::MessageView> parsedView() const noexcept;

    /**
     * @brief Attaches the transport ownership lease travelling with this message.
     */
    void setLease(Backend::Lease lease) noexcept;

    /**
     * @brief Returns the ownership lease so the consuming worker can move it out for settlement.
     *
     * Worker queues expose drained tasks as const views; the lease is settlement state rather than
     * message content, hence it is mutable.
     */
    [[nodiscard]] Backend::Lease& lease() const noexcept;

private:
    void setChannelName(std::string_view name) noexcept;

    std::array<char, InlineNameCapacity> m_inlineName { };
    std::uint8_t m_inlineNameLen { 0 };
    std::array<std::byte, SmallBufferSize> m_inlineBuffer;
    std::size_t m_inlineSize { 0 };
    Common::Memory::DynamicBuffer m_spillBuffer;
    Common::Compat::span<const std::byte> m_leasedView { };
    bool m_leased { false };
    Backend::PayloadFormat m_leasedFormat { Backend::PayloadFormat::Raw };
    std::optional<ParsedEnvelopeMeta> m_parsedEnvelope { };
    mutable Backend::Lease m_lease;
};

} // namespace Core::Threading
