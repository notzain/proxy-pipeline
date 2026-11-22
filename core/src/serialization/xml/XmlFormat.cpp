#include "core/serialization/xml/XmlFormat.hpp"
#include "XmlScalarParser.hpp"

#if defined(PROXY_HAS_PUGIXML) && PROXY_HAS_PUGIXML

#include <pugixml.hpp>
#include <sstream>

namespace Core::Serialization::Xml {

namespace {

    std::string primitiveToString(const Ir::Value& val)
    {
        if (val.isNull()) {
            return "";
        }
        if (auto b = val.asBool()) {
            return *b ? "true" : "false";
        }
        if (val.isInt()) {
            return std::to_string(*val.asInt());
        }
        if (val.isUInt()) {
            return std::to_string(*val.asUInt());
        }
        if (val.isDouble()) {
            return std::to_string(*val.asDouble());
        }
        if (auto s = val.asStringView()) {
            return std::string(*s);
        }
        return "";
    }

    void buildXmlNode(const Ir::Value& val, pugi::xml_node& node, const XmlFormat::AttrPredicate& isAttr)
    {
        if (val.isNull()) {
            return;
        }
        if (auto b = val.asBool()) {
            node.text().set(*b ? "true" : "false");
            return;
        }
        if (val.isInt()) {
            node.text().set(std::to_string(*val.asInt()).c_str());
            return;
        }
        if (val.isUInt()) {
            node.text().set(std::to_string(*val.asUInt()).c_str());
            return;
        }
        if (val.isDouble()) {
            node.text().set(std::to_string(*val.asDouble()).c_str());
            return;
        }
        if (auto s = val.asStringView()) {
            node.text().set(std::string(*s).c_str());
            return;
        }
        if (auto* arr = val.asArray()) {
            for (const auto& item : *arr) {
                pugi::xml_node itemNode = node.append_child("item");
                buildXmlNode(item, itemNode, isAttr);
            }
            return;
        }
        if (auto* obj = val.asObject()) {
            for (const auto& [fieldName, fieldValue] : *obj) {
                if (isAttr && isAttr(fieldName)) {
                    node.append_attribute(fieldName.c_str()).set_value(primitiveToString(fieldValue).c_str());
                } else {
                    pugi::xml_node fieldNode = node.append_child(fieldName.c_str());
                    buildXmlNode(fieldValue, fieldNode, isAttr);
                }
            }
            return;
        }
    }

    Ir::Value parseXmlNode(const pugi::xml_node& node, bool inPlace)
    {
        // Count child elements
        std::size_t childCount = 0;
        bool allItems = true;
        for (const auto& child : node.children()) {
            if (child.type() == pugi::node_element) {
                ++childCount;
                if (std::string_view(child.name()) != "item") {
                    allItems = false;
                }
            }
        }

        // Count attributes
        std::size_t attrCount = 0;
        for ([[maybe_unused]] const auto& attr : node.attributes()) {
            ++attrCount;
        }

        if (childCount == 0 && attrCount == 0) {
            const std::string_view trimmed = Detail::trimWhitespace(node.text().as_string());
            if (trimmed.empty()) {
                Ir::Value val;
                val.raw() = Ir::ObjectType { };
                return val;
            }
            return Detail::parseScalarValue(trimmed, inPlace);
        }

        if (allItems && childCount > 0 && attrCount == 0) {
            // Array of items
            Ir::ArrayType arr;
            arr.reserve(childCount);
            for (const auto& child : node.children()) {
                if (child.type() == pugi::node_element) {
                    arr.push_back(parseXmlNode(child, inPlace));
                }
            }
            Ir::Value val;
            val.raw() = std::move(arr);
            return val;
        }

        // Object with attributes and/or child elements
        Ir::ObjectType obj;
        for (const auto& attr : node.attributes()) {
            obj[attr.name()] = Detail::parseScalarValue(attr.value(), inPlace);
        }

        // Parse child elements into object fields
        for (const auto& child : node.children()) {
            if (child.type() == pugi::node_element) {
                obj[child.name()] = parseXmlNode(child, inPlace);
            }
        }

        Ir::Value val;
        val.raw() = std::move(obj);
        return val;
    }

} // namespace

std::string XmlFormat::encodeInternal(const Ir::Value& ir, const Options& options, const AttrPredicate& isAttr)
{
    pugi::xml_document doc;
    pugi::xml_node rootNode = doc.append_child(options.rootName.c_str());
    buildXmlNode(ir, rootNode, isAttr);

    std::ostringstream oss;
    pugi::xml_writer_stream writer(oss);
    std::string indent(options.indentSpaces > 0 ? options.indentSpaces : 1, ' ');
    doc.save(writer, options.indentSpaces > 0 ? indent.c_str() : "", pugi::format_default | pugi::format_no_declaration);
    return oss.str();
}

std::optional<Ir::Value> XmlFormat::decode(std::string_view input, const Options& options)
{
    pugi::xml_document doc;
    pugi::xml_parse_result result = doc.load_buffer(input.data(), input.size());
    if (!result) {
        return std::nullopt;
    }

    pugi::xml_node rootNode = options.rootName.empty() ? doc.first_child() : doc.child(options.rootName.c_str());
    if (!rootNode) {
        rootNode = doc.first_child();
    }
    if (!rootNode) {
        return std::nullopt;
    }

    return parseXmlNode(rootNode, /*inPlace=*/false);
}

std::optional<Ir::Value> XmlFormat::decodeInPlace(void* data, std::size_t size, const Options& options)
{
    pugi::xml_document doc;
    pugi::xml_parse_result result = doc.load_buffer_inplace(data, size);
    if (!result) {
        return std::nullopt;
    }

    pugi::xml_node rootNode = options.rootName.empty() ? doc.first_child() : doc.child(options.rootName.c_str());
    if (!rootNode) {
        rootNode = doc.first_child();
    }
    if (!rootNode) {
        return std::nullopt;
    }

    return parseXmlNode(rootNode, /*inPlace=*/true);
}

} // namespace Core::Serialization::Xml

#endif // PROXY_HAS_PUGIXML
