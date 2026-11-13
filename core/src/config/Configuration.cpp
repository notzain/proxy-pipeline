#include "core/config/Configuration.hpp"
#include "core/serialization/json/JsonFormat.hpp"
#include <charconv>
#include <fstream>
#include <sstream>

namespace Core::Config {

namespace {

    const Core::Serialization::Ir::Value* traversePath(const Core::Serialization::Ir::Value* root, std::string_view path)
    {
        if (!root || path.empty()) {
            return root;
        }

        const auto* current = root;
        size_t start = 0;

        while (start < path.size()) {
            auto dotPos = path.find('.', start);
            auto segment = (dotPos == std::string_view::npos)
                ? path.substr(start)
                : path.substr(start, dotPos - start);

            start = (dotPos == std::string_view::npos) ? path.size() : dotPos + 1;

            if (segment.empty()) {
                continue;
            }

            if (current->isObject()) {
                current = current->findField(segment);
                if (!current) {
                    return nullptr;
                }
            } else if (current->isArray()) {
                size_t index = 0;
                auto [ptr, ec] = std::from_chars(segment.data(), segment.data() + segment.size(), index);
                if (ec != std::errc()) {
                    return nullptr;
                }
                const auto* arr = current->asArray();
                if (!arr || index >= arr->size()) {
                    return nullptr;
                }
                current = &(*arr)[index];
            } else {
                return nullptr;
            }
        }

        return current;
    }

} // namespace

Configuration::Configuration()
    : m_root(std::make_shared<Core::Serialization::Ir::Value>(Core::Serialization::Ir::ObjectType {}))
    , m_node(m_root.get())
{
}

Configuration::Configuration(std::shared_ptr<const Core::Serialization::Ir::Value> root,
    const Core::Serialization::Ir::Value* node)
    : m_root(std::move(root))
    , m_node(node)
{
}

std::optional<Configuration> Configuration::fromJson(std::string_view jsonStr)
{
    auto decoded = Core::Serialization::Json::JsonFormat::decode(jsonStr);
    if (!decoded) {
        return std::nullopt;
    }
    auto rootPtr = std::make_shared<Core::Serialization::Ir::Value>(std::move(*decoded));
    const auto* nodePtr = rootPtr.get();
    return Configuration(std::move(rootPtr), nodePtr);
}

std::optional<Configuration> Configuration::fromJsonFile(const std::filesystem::path& path)
{
    std::ifstream file(path);
    if (!file.is_open()) {
        return std::nullopt;
    }

    std::stringstream buffer;
    buffer << file.rdbuf();
    return fromJson(buffer.str());
}

bool Configuration::has(std::string_view key) const noexcept
{
    if (!m_node) {
        return false;
    }
    return traversePath(m_node, key) != nullptr;
}

std::optional<std::string> Configuration::getString(std::string_view key) const
{
    if (!m_node) {
        return std::nullopt;
    }

    const auto* target = traversePath(m_node, key);
    if (!target) {
        return std::nullopt;
    }

    if (auto sv = target->asStringView()) {
        return std::string(*sv);
    }
    if (auto b = target->asBool()) {
        return *b ? std::string("true") : std::string("false");
    }
    if (auto i = target->asInt()) {
        return std::to_string(*i);
    }
    if (auto u = target->asUInt()) {
        return std::to_string(*u);
    }
    if (auto d = target->asDouble()) {
        return std::to_string(*d);
    }

    return std::nullopt;
}

std::optional<Configuration> Configuration::get(std::string_view path) const
{
    if (!m_node) {
        return std::nullopt;
    }
    const auto* target = traversePath(m_node, path);
    if (!target) {
        return std::nullopt;
    }
    return Configuration(m_root, target);
}

std::vector<Configuration> Configuration::children(std::string_view path) const
{
    std::vector<Configuration> result;
    if (!m_node) {
        return result;
    }

    const auto* target = path.empty() ? m_node : traversePath(m_node, path);
    if (!target) {
        return result;
    }

    if (const auto* arr = target->asArray()) {
        result.reserve(arr->size());
        for (const auto& elem : *arr) {
            result.emplace_back(Configuration(m_root, &elem));
        }
    } else if (const auto* obj = target->asObject()) {
        result.reserve(obj->size());
        for (const auto& [k, v] : *obj) {
            result.emplace_back(Configuration(m_root, &v));
        }
    }

    return result;
}

void Configuration::set(std::string key, std::string value)
{
    auto mutableRoot = std::make_shared<Core::Serialization::Ir::Value>(m_root ? *m_root : Core::Serialization::Ir::Value(Core::Serialization::Ir::ObjectType {}));
    if (!mutableRoot->isObject()) {
        *mutableRoot = Core::Serialization::Ir::ObjectType {};
    }

    auto* current = mutableRoot.get();
    std::string_view path(key);
    size_t start = 0;

    while (start < path.size()) {
        auto dotPos = path.find('.', start);
        auto segment = (dotPos == std::string_view::npos)
            ? path.substr(start)
            : path.substr(start, dotPos - start);

        start = (dotPos == std::string_view::npos) ? path.size() : dotPos + 1;

        if (segment.empty()) {
            continue;
        }

        if (start >= path.size()) {
            current->setField(std::string(segment), Core::Serialization::Ir::Value(std::move(value)));
            break;
        }

        auto* next = current->findField(segment);
        if (!next || !next->isObject()) {
            current->setField(std::string(segment), Core::Serialization::Ir::ObjectType { });
            next = current->findField(segment);
        }
        current = const_cast<Core::Serialization::Ir::Value*>(next);
    }

    m_root = std::move(mutableRoot);
    m_node = m_root.get();
}

void Configuration::set(std::string key, std::vector<std::string> values)
{
    auto mutableRoot = std::make_shared<Core::Serialization::Ir::Value>(m_root ? *m_root : Core::Serialization::Ir::Value(Core::Serialization::Ir::ObjectType {}));
    if (!mutableRoot->isObject()) {
        *mutableRoot = Core::Serialization::Ir::ObjectType {};
    }

    auto* current = mutableRoot.get();
    std::string_view path(key);
    size_t start = 0;

    while (start < path.size()) {
        auto dotPos = path.find('.', start);
        auto segment = (dotPos == std::string_view::npos)
            ? path.substr(start)
            : path.substr(start, dotPos - start);

        start = (dotPos == std::string_view::npos) ? path.size() : dotPos + 1;

        if (segment.empty()) {
            continue;
        }

        if (start >= path.size()) {
            Core::Serialization::Ir::ArrayType arr;
            arr.reserve(values.size());
            for (auto&& val : values) {
                arr.emplace_back(std::move(val));
            }
            current->setField(std::string(segment), Core::Serialization::Ir::Value(std::move(arr)));
            break;
        }

        auto* next = current->findField(segment);
        if (!next || !next->isObject()) {
            current->setField(std::string(segment), Core::Serialization::Ir::ObjectType { });
            next = current->findField(segment);
        }
        current = const_cast<Core::Serialization::Ir::Value*>(next);
    }

    m_root = std::move(mutableRoot);
    m_node = m_root.get();
}

} // namespace Core::Config
