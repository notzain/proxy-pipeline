#pragma once

#include "common/compat/Span.hpp"
#include <cstddef>
#include <optional>
#include <vector>

namespace Core::Net::Framing {

/**
 * @brief Represents a parsed, discrete message frame extracted from an incoming byte stream.
 */
struct Frame {
    /**
     * @brief The application payload bytes of the message (framing headers/delimiters stripped or isolated).
     */
    std::vector<std::byte> payload;

    /**
     * @brief The original wire frame bytes (including delimiters, length headers, or envelopes)
     * preserved for bit-for-bit indistinguishable retransmission downstream.
     */
    std::vector<std::byte> rawWireFrame;
};

/**
 * @brief Abstract interface for parsing continuous TCP byte streams into discrete message frames.
 */
class IFramingParser {
public:
    virtual ~IFramingParser() = default;

    /**
     * @brief Ingests an incoming raw chunk from the network socket into the internal accumulator.
     * @param chunk Non-owning view of newly received bytes from socket read.
     */
    virtual void pushChunk(Common::Compat::span<const std::byte> chunk) = 0;

    /**
     * @brief Attempts to extract the next complete frame from the internal buffer.
     * @return Frame if a complete message boundary has been identified, or std::nullopt if more bytes are needed.
     */
    [[nodiscard]] virtual std::optional<Frame> nextFrame() = 0;

    /**
     * @brief Resets parser state and discards any buffered partial stream data.
     */
    virtual void reset() = 0;

    /**
     * @brief Returns the number of unparsed bytes currently held in the accumulator buffer.
     */
    [[nodiscard]] virtual std::size_t bufferedBytes() const noexcept = 0;
};

} // namespace Core::Net::Framing
