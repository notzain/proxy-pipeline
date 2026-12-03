#include "backend/uds/UdsStreamHeader.hpp"
#include "common/io/WireFormat.hpp"

namespace Proxy::Backend::Uds {

void UdsStreamHeader::encode(Common::Compat::span<std::byte> dst) const noexcept
{
    if (dst.size() < WireSize) {
        return;
    }
    Common::IO::Wire::writeUint32Be(dst.data(), Magic);
    Common::IO::Wire::writeUint32Be(dst.data() + 4, payloadLength);
}

std::optional<UdsStreamHeader> UdsStreamHeader::decode(Common::Compat::span<const std::byte> src) noexcept
{
    if (src.size() < WireSize) {
        return std::nullopt;
    }
    const std::uint32_t magic = Common::IO::Wire::readUint32Be(src.data());
    if (magic != Magic) {
        return std::nullopt;
    }
    return UdsStreamHeader { .payloadLength = Common::IO::Wire::readUint32Be(src.data() + 4) };
}

} // namespace Proxy::Backend::Uds
