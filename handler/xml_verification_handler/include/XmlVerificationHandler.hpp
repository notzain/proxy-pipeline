#pragma once

#include "common/compat/Span.hpp"
#include "core/handler/PipelineHandler.hpp"
#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace Proxy::Handler {

/**
 * @brief Forward declaration of internal schema validator implementation (PIMPL pattern)
 * to keep concrete libxml2 headers out of the public header.
 */
class XmlSchemaValidator;

/**
 * @brief Handler that validates incoming XML messages against an XSD schema.
 *
 * Messages that satisfy the schema are forwarded to the configured output channel.
 * Messages that fail schema validation or contain malformed XML are rejected/discarded.
 */
class XmlVerificationHandler : public Core::Handler::PipelineHandler {
public:
    explicit XmlVerificationHandler(::Backend::IBackend& backend);

    ~XmlVerificationHandler() override;

    /**
     * @brief Ingress callback for incoming enveloped messages.
     * Validates message.payload() against schema and forwards full message to output channel if valid.
     *
     * @param channelName Name of the channel that received the message.
     * @param message Validated view of the received enveloped message.
     */
    Backend::MessageResult onMessageReceived(std::string_view channelName, const Backend::MessageView& message) override;

    /**
     * @brief Vectorized ingress callback populating per-message outcomes.
     *
     * @param channelName Name of the channel that received the messages.
     * @param messages Vectorized view of message views.
     * @param outResults Output span populated with per-message processing outcomes in input order.
     */
    void onBatchReceived(
        std::string_view channelName,
        Common::Compat::span<const Backend::MessageView> messages,
        Common::Compat::span<Backend::MessageResult> outResults) override;

    /**
     * @brief Validates an XML byte buffer against the loaded schema.
     *
     * @param xmlData Non-owning span of the XML document.
     * @return true If valid according to the schema, false otherwise.
     */
    [[nodiscard]] bool validate(Common::Compat::span<const std::byte> xmlData) const;

    /**
     * @brief Checks if the schema was successfully parsed and loaded.
     *
     * @return true If schema is valid and ready, false otherwise.
     */
    [[nodiscard]] bool isSchemaLoaded() const noexcept;

protected:
    /**
     * @brief Configures XmlVerificationHandler, loads schema from 'xml.xsd_path' or 'xml.xsd_content'.
     *
     * @param config Configuration store.
     * @return true If schema loading succeeded, false otherwise.
     */
    bool onConfigure(const Core::Config::Configuration& config) override;

private:
    struct BatchPool;
    std::unique_ptr<XmlSchemaValidator> m_validator;
    std::unique_ptr<BatchPool> m_batchPool;
    mutable std::atomic<std::size_t> m_rejectedCount { 0 };
    mutable std::atomic<std::thread::id> m_primaryCallerThread { };
    mutable std::atomic<bool> m_externalThreadPoolDetected { false };
};

} // namespace Proxy::Handler
