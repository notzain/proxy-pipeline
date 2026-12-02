#include "core/metadata/MetadataCatalog.hpp"
#include "core/net/TcpMetadata.hpp"
#include "core/net/UdpMetadata.hpp"
#include "core/serialization/json/JsonFormat.hpp"
#include <mutex>

namespace Core::Metadata {

MetadataCatalog::MetadataCatalog()
{
    // Register built-in Core metadata types directly on this instance
    registerTypeInstance<Core::Net::UdpMetadata>();
    registerTypeInstance<Core::Net::TcpMetadata>();
}

MetadataCatalog& MetadataCatalog::instance()
{
    static MetadataCatalog catalog;
    return catalog;
}

void MetadataCatalog::registerFn(Backend::ProtocolId proto, ToIrFn fn)
{
    std::unique_lock lock(m_mutex);
    m_converters[proto] = std::move(fn);
}

void MetadataCatalog::registerFieldExtractorFn(Backend::ProtocolId proto, FieldExtractorFn fn)
{
    std::unique_lock lock(m_mutex);
    m_fieldExtractors[proto] = std::move(fn);
}

std::optional<Serialization::Ir::Value> MetadataCatalog::toIr(Backend::ProtocolId proto, Common::Compat::span<const std::byte> bytes)
{
    auto& catalog = instance();
    ToIrFn fn;
    {
        std::shared_lock lock(catalog.m_mutex);
        auto it = catalog.m_converters.find(proto);
        if (it != catalog.m_converters.end()) {
            fn = it->second;
        }
    }
    if (fn) {
        return fn(bytes);
    }
    return std::nullopt;
}

std::optional<Serialization::Ir::Value> MetadataCatalog::getField(Backend::ProtocolId proto, Common::Compat::span<const std::byte> bytes, std::string_view fieldName)
{
    auto& catalog = instance();
    FieldExtractorFn extractor;
    {
        std::shared_lock lock(catalog.m_mutex);
        auto it = catalog.m_fieldExtractors.find(proto);
        if (it != catalog.m_fieldExtractors.end()) {
            extractor = it->second;
        }
    }
    if (extractor) {
        return extractor(bytes, fieldName);
    }

    // Fallback: convert to IR object and look up field
    auto ir = toIr(proto, bytes);
    if (!ir || !ir->isObject()) {
        return std::nullopt;
    }
    const auto* field = ir->findField(fieldName);
    if (!field) {
        return std::nullopt;
    }
    return *field;
}

std::string MetadataCatalog::formatJson(Backend::ProtocolId proto, Common::Compat::span<const std::byte> bytes, bool pretty)
{
    auto ir = toIr(proto, bytes);
    if (!ir) {
        return "{}";
    }
    Serialization::Json::JsonOptions opts;
    opts.indent = pretty ? 2 : -1;
    return Serialization::Json::JsonFormat::encode(*ir, opts);
}

} // namespace Core::Metadata
