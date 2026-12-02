#include "XmlVerificationHandler.hpp"

#if defined(PROXY_HAS_LIBXML2) && PROXY_HAS_LIBXML2

#include "XmlSchemaValidator.hpp"
#include "backend/IBackend.hpp"
#include "backend/message/MessageView.hpp"
#include "common/diagnostics/RateLimitedLogging.hpp"
#include "common/memory/SmallSpanBuffer.hpp"
#include "core/config/Configuration.hpp"
#include "core/config/EmbeddedFile.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <cstddef>

namespace Proxy::Handler {

XmlVerificationHandler::XmlVerificationHandler(::Backend::IBackend& backend)
    : Core::Handler::IHandler(backend, Core::Handler::TopologySpec::pipeline())
{
}

XmlVerificationHandler::~XmlVerificationHandler() = default;

bool XmlVerificationHandler::onConfigure(const Core::Config::Configuration& config)
{
    auto schemaResource = Core::Config::EmbeddedFile::fromConfig(config, "xml.xsd");
    if (!schemaResource.has_value()) {
        PROXY_LOG_ERROR("Missing mandatory configuration: 'xml.xsd_content' or 'xml.xsd_path'");
        return false;
    }

    m_validator = std::make_unique<XmlSchemaValidator>(*schemaResource);

    if (!isSchemaLoaded()) {
        PROXY_LOG_ERROR("Failed to compile XSD schema.");
        return false;
    }

    return true;
}

bool XmlVerificationHandler::isSchemaLoaded() const noexcept
{
    return m_validator && m_validator->isLoaded();
}

bool XmlVerificationHandler::validate(Common::Compat::span<const std::byte> xmlData) const
{
    return m_validator && m_validator->validate(xmlData);
}

Backend::MessageResult XmlVerificationHandler::onMessageReceived(std::string_view channelName, const Backend::MessageView& message)
{
    if (validate(message.payload())) {
        PROXY_LOG_DEBUG("Message from '{}' ({} bytes payload) verified against XSD schema. Forwarding to '{}'...",
            channelName, message.payload().size(), outputChannel().name());
        return forwardTo(outputChannel(), message);
    }

    const auto rejected = m_rejectedCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (Common::Diagnostics::shouldLogEventCount(rejected)) {
        PROXY_LOG_WARN("Message from '{}' ({} bytes payload) REJECTED by XSD schema (count={}). Discarding message.",
            channelName, message.payload().size(), rejected);
    }
    return Backend::Dropped {
        .reason = "Rejected: XSD schema validation failure",
        .errorCode = 400
    };
}

void XmlVerificationHandler::onBatchReceived(
    std::string_view channelName,
    Common::Compat::span<const Backend::MessageView> messages,
    Common::Compat::span<Backend::MessageResult> outResults)
{
    if (messages.empty())
        return;

    const auto count = std::min(messages.size(), outResults.size());
    Common::Memory::SmallSpanBuffer<std::size_t, 128> validIndices(count);
    std::size_t validCount = 0;

    for (std::size_t i = 0; i < count; ++i) {
        if (validate(messages[i].payload())) {
            validIndices[validCount++] = i;
        } else {
            const auto rejected = m_rejectedCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if (Common::Diagnostics::shouldLogEventCount(rejected)) {
                PROXY_LOG_WARN("Message from '{}' ({} bytes payload) REJECTED by XSD schema (count={}). Discarding message.",
                    channelName, messages[i].payload().size(), rejected);
            }
            outResults[i] = Backend::Dropped {
                .reason = "Rejected: XSD schema validation failure",
                .errorCode = 400
            };
        }
    }

    if (validCount > 0) {
        forwardSelectedBatchTo(outputChannel(), messages, validIndices.span(validCount), outResults);
    }
}

} // namespace Proxy::Handler

#endif // PROXY_HAS_LIBXML2
