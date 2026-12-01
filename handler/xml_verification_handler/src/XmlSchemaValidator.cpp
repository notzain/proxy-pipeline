#include "XmlSchemaValidator.hpp"

#if defined(PROXY_HAS_LIBXML2) && PROXY_HAS_LIBXML2

#include "core/config/EmbeddedFile.hpp"
#include "log/Log.hpp"

#include <libxml/parser.h>
#include <libxml/xmlschemas.h>

namespace {
extern "C" void xmlSilentErrorCallback(void*, const char*, ...)
{
}

extern "C" void xmlSilentWarningCallback(void*, const char*, ...)
{
}
} // namespace

namespace Proxy::Handler {

XmlSchemaValidator::XmlSchemaValidator(const Core::Config::EmbeddedFile& file)
{
    if (file.isEmbedded()) {
        *this = XmlSchemaValidator(file.content());
    } else {
        *this = XmlSchemaValidator(file.path());
    }
}

XmlSchemaValidator::XmlSchemaValidator(const std::filesystem::path& schemaPath)
{
    xmlInitParser();

    xmlSchemaParserCtxtPtr parserCtxt = xmlSchemaNewParserCtxt(schemaPath.c_str());
    if (!parserCtxt) {
        PROXY_LOG_ERROR("Failed to create XSD parser context for '{}'", schemaPath.string());
        return;
    }

    m_schema = xmlSchemaParse(parserCtxt);
    xmlSchemaFreeParserCtxt(parserCtxt);

    if (!m_schema) {
        PROXY_LOG_ERROR("Failed to parse XSD schema from '{}'", schemaPath.string());
        return;
    }

    m_loaded = true;
    PROXY_LOG_INFO("Loaded and compiled XSD schema: {}", schemaPath.string());
}

XmlSchemaValidator::XmlSchemaValidator(std::string_view schemaContent)
{
    xmlInitParser();

    if (schemaContent.empty()) {
        PROXY_LOG_ERROR("Cannot parse empty schema content");
        return;
    }

    xmlSchemaParserCtxtPtr parserCtxt = xmlSchemaNewMemParserCtxt(
        schemaContent.data(),
        static_cast<int>(schemaContent.size()));
    if (!parserCtxt) {
        PROXY_LOG_ERROR("Failed to create in-memory XSD parser context");
        return;
    }

    m_schema = xmlSchemaParse(parserCtxt);
    xmlSchemaFreeParserCtxt(parserCtxt);

    if (!m_schema) {
        PROXY_LOG_ERROR("Failed to parse in-memory XSD schema");
        return;
    }

    m_loaded = true;
    PROXY_LOG_INFO("Loaded and compiled in-memory XSD schema ({} bytes)", schemaContent.size());
}

XmlSchemaValidator::~XmlSchemaValidator()
{
    if (m_schema) {
        xmlSchemaFree(m_schema);
        m_schema = nullptr;
    }
}

XmlSchemaValidator::XmlSchemaValidator(XmlSchemaValidator&& other) noexcept
    : m_schema(other.m_schema)
    , m_loaded(other.m_loaded)
{
    other.m_schema = nullptr;
    other.m_loaded = false;
}

XmlSchemaValidator& XmlSchemaValidator::operator=(XmlSchemaValidator&& other) noexcept
{
    if (this != &other) {
        if (m_schema) {
            xmlSchemaFree(m_schema);
        }
        m_schema = other.m_schema;
        m_loaded = other.m_loaded;
        other.m_schema = nullptr;
        other.m_loaded = false;
    }
    return *this;
}

bool XmlSchemaValidator::isLoaded() const noexcept
{
    return m_loaded;
}

bool XmlSchemaValidator::validate(Common::Compat::span<const std::byte> xmlData) const
{
    if (!m_loaded || !m_schema) {
        return false;
    }

    if (xmlData.empty()) {
        return false;
    }

    // Fast-path structural pre-filter: ensure basic XML tag framing (<...>) before invoking libxml2
    std::string_view sv(reinterpret_cast<const char*>(xmlData.data()), xmlData.size());
    auto firstOpen = sv.find('<');
    auto lastClose = sv.rfind('>');
    if (firstOpen == std::string_view::npos || lastClose == std::string_view::npos || firstOpen >= lastClose) {
        return false;
    }

    // Thread-local push parser & validation contexts: streams SAX events directly into
    // libxml2's XSD validator via xmlSchemaSAXPlug without constructing a DOM tree.
    static thread_local struct ThreadLocalContexts {
        xmlSchemaPtr cachedSchema { nullptr };
        xmlSchemaValidCtxtPtr validCtxt { nullptr };
        xmlParserCtxtPtr parserCtxt { nullptr };
        xmlSAXHandlerPtr defaultSax { nullptr };
        void* defaultUserData { nullptr };

        ThreadLocalContexts()
        {
            parserCtxt = xmlCreatePushParserCtxt(nullptr, nullptr, nullptr, 0, nullptr);
            if (parserCtxt) {
                defaultSax = parserCtxt->sax;
                defaultUserData = parserCtxt->userData;
            }
        }

        ~ThreadLocalContexts()
        {
            if (parserCtxt) {
                parserCtxt->sax = defaultSax;
                parserCtxt->userData = defaultUserData;
                if (parserCtxt->myDoc) {
                    xmlFreeDoc(parserCtxt->myDoc);
                    parserCtxt->myDoc = nullptr;
                }
                xmlFreeParserCtxt(parserCtxt);
            }
            if (validCtxt) {
                xmlSchemaFreeValidCtxt(validCtxt);
            }
        }
    } tl;

    if (tl.cachedSchema != m_schema || !tl.validCtxt) {
        if (tl.validCtxt) {
            xmlSchemaFreeValidCtxt(tl.validCtxt);
        }
        tl.validCtxt = xmlSchemaNewValidCtxt(m_schema);
        tl.cachedSchema = m_schema;
        if (tl.validCtxt) {
            xmlSchemaSetValidErrors(tl.validCtxt, xmlSilentErrorCallback, xmlSilentWarningCallback, nullptr);
        }
    }

    if (!tl.validCtxt) {
        return false;
    }

    if (!tl.parserCtxt) {
        tl.parserCtxt = xmlCreatePushParserCtxt(nullptr, nullptr, nullptr, 0, nullptr);
        if (!tl.parserCtxt) {
            return false;
        }
        tl.defaultSax = tl.parserCtxt->sax;
        tl.defaultUserData = tl.parserCtxt->userData;
    }

    if (tl.parserCtxt->myDoc) {
        xmlFreeDoc(tl.parserCtxt->myDoc);
        tl.parserCtxt->myDoc = nullptr;
    }

    xmlSAXHandlerPtr sax = nullptr;
    void* userData = nullptr;
    xmlSchemaSAXPlugPtr plug = xmlSchemaSAXPlug(tl.validCtxt, &sax, &userData);
    if (!plug) {
        return false;
    }

    tl.parserCtxt->sax = tl.defaultSax;
    tl.parserCtxt->userData = tl.defaultUserData;
    xmlCtxtResetPush(tl.parserCtxt, nullptr, 0, "noname.xml", nullptr);
    xmlCtxtUseOptions(tl.parserCtxt, XML_PARSE_NONET | XML_PARSE_NOWARNING | XML_PARSE_NOERROR);

    tl.parserCtxt->sax = sax;
    tl.parserCtxt->userData = userData;

    const int parseErr = xmlParseChunk(
        tl.parserCtxt,
        reinterpret_cast<const char*>(xmlData.data()),
        static_cast<int>(xmlData.size()),
        1);
    const bool wellFormed = (parseErr == 0 && tl.parserCtxt->wellFormed != 0);

    tl.parserCtxt->sax = tl.defaultSax;
    tl.parserCtxt->userData = tl.defaultUserData;
    if (tl.parserCtxt->myDoc) {
        xmlFreeDoc(tl.parserCtxt->myDoc);
        tl.parserCtxt->myDoc = nullptr;
    }
    xmlSchemaSAXUnplug(plug);

    return wellFormed && (xmlSchemaIsValid(tl.validCtxt) == 1);
}

} // namespace Proxy::Handler

#endif // PROXY_HAS_LIBXML2
