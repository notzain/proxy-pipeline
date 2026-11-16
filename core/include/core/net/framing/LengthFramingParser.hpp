#pragma once

#include "core/net/framing/IFramingParser.hpp"
#include "core/serialization/TypeTraits.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace Core::Net::Framing {

enum class Endianness {
    Big,
    Little
};

} // namespace Core::Net::Framing

namespace Core::Serialization {

template <>
struct EnumTraits<Core::Net::Framing::Endianness> {
    static constexpr auto entries()
    {
        return std::array {
            Core::Serialization::enumEntry("big", Core::Net::Framing::Endianness::Big),
            Core::Serialization::enumEntry("little", Core::Net::Framing::Endianness::Little)
        };
    }
};

} // namespace Core::Serialization

namespace Core::Net::Framing {

/**
 * @brief Configuration settings for length-prefixed stream framing.
 */
struct LengthFramingConfig {
    std::size_t lengthBytes { 4 }; ///< 1, 2, 4, or 8 bytes integer field.
    Endianness endianness { Endianness::Big }; ///< Big-endian (network order) or Little-endian.
    bool lengthIncludesPrefix { false }; ///< True if length value includes the prefix bytes themselves.
    std::size_t maxFrameSize { 16 * 1024 * 1024 }; ///< Maximum allowed frame size (default 16MB) to guard against corruption/OOM.
};

/**
 * @brief Parser that extracts messages framed by an initial fixed-width integer length prefix.
 */
class LengthFramingParser : public IFramingParser {
public:
    explicit LengthFramingParser(LengthFramingConfig config = { });
    ~LengthFramingParser() override = default;

    void pushChunk(Common::Compat::span<const std::byte> chunk) override;
    [[nodiscard]] std::optional<Frame> nextFrame() override;
    void reset() override;
    [[nodiscard]] std::size_t bufferedBytes() const noexcept override;

private:
    [[nodiscard]] std::optional<std::size_t> decodeLength() const noexcept;

    LengthFramingConfig m_config;
    std::vector<std::byte> m_buffer;
};

} // namespace Core::Net::Framing
