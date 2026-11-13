#include "XmlVerificationHandler.hpp"

#if defined(PROXY_HAS_LIBXML2) && PROXY_HAS_LIBXML2

#include "XmlSchemaValidator.hpp"
#include "backend/IBackend.hpp"
#include "backend/message/MessageView.hpp"
#include "common/memory/SmallSpanBuffer.hpp"
#include "core/config/Configuration.hpp"
#include "core/config/EmbeddedFile.hpp"
#include "log/Log.hpp"

namespace Proxy::Handler {

XmlVerificationHandler::XmlVerificationHandler(::Backend::IBackend& backend)
    : Core::Handler::PipelineHandler(backend)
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
        const auto outputChannelName = outputChannel().name();
        PROXY_LOG_DEBUG("Message from '{}' ({} bytes payload) verified against XSD schema. Forwarding to '{}'...",
            channelName, message.payload().size(), outputChannelName);
        if (!outputChannel().send(message)) {
            PROXY_LOG_WARN("Failed to forward validated message to '{}'", outputChannelName);
        }
        return Backend::Forwarded { .channel = outputChannelName };
    }

    PROXY_LOG_WARN("Message from '{}' ({} bytes payload) REJECTED by XSD schema. Discarding message.",
        channelName, message.payload().size());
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

    Common::Memory::SmallSpanBuffer<Backend::MessageView, 64> validMessages(messages.size());
    std::size_t validCount = 0;
    const auto count = std::min(messages.size(), outResults.size());

    for (std::size_t i = 0; i < count; ++i) {
        const auto& msg = messages[i];
        if (validate(msg.payload())) {
            validMessages[validCount++] = msg;
            outResults[i] = Backend::Forwarded { .channel = outputChannel().name() };
        } else {
            PROXY_LOG_WARN("Message from '{}' ({} bytes payload) REJECTED by XSD schema. Discarding message.",
                channelName, msg.payload().size());
            outResults[i] = Backend::Dropped {
                .reason = "Rejected: XSD schema validation failure",
                .errorCode = 400
            };
        }
    }

    if (validCount > 0) {
        outputChannel().sendBatch(validMessages.span(validCount));
    }
}

} // namespace Proxy::Handler

#endif // PROXY_HAS_LIBXML2
