#include "PortCondition.hpp"
#include "core/metadata/MetadataCatalog.hpp"
#include <arpa/inet.h>

namespace Proxy::Handler {

PortCondition::PortCondition(std::uint16_t port)
    : m_port(port)
{
}

bool PortCondition::matches(const Backend::MessageView& message) const noexcept
{
    try {
        const auto field = Core::Metadata::MetadataCatalog::getField(
            message.protocol(),
            message.metadata(),
            "src_port");
        if (!field) {
            return false;
        }
        const auto rawPort = field->asUInt();
        if (!rawPort) {
            return false;
        }
        const std::uint16_t clientPort = ntohs(static_cast<std::uint16_t>(*rawPort));
        return clientPort == m_port;
    } catch (...) {
        return false;
    }
}

std::unique_ptr<IRouteCondition> PortCondition::clone() const
{
    return std::make_unique<PortCondition>(*this);
}

std::uint16_t PortCondition::port() const noexcept
{
    return m_port;
}

} // namespace Proxy::Handler
