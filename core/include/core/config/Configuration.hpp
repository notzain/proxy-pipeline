#pragma once

#include "backend/IConfig.hpp"
#include "core/serialization/TypeTraits.hpp"
#include "core/serialization/ir/Converter.hpp"
#include "core/serialization/ir/Value.hpp"
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Core::Config {

/**
 * @brief Value-based hierarchical configuration store implementing Backend::IConfig.
 *
 * Guaranteed to be always valid upon construction.
 */
class Configuration : public Backend::IConfig {
public:
    // Creates an empty, valid root object {}.
    Configuration();

    // Value semantics: default copy and move operations
    Configuration(const Configuration&) = default;
    Configuration& operator=(const Configuration&) = default;
    Configuration(Configuration&&) noexcept = default;
    Configuration& operator=(Configuration&&) noexcept = default;
    ~Configuration() override = default;

    // --- Ingestion Factories (Returns std::optional<Configuration>) ---
    [[nodiscard]] static std::optional<Configuration> fromJson(std::string_view jsonStr);
    [[nodiscard]] static std::optional<Configuration> fromJsonFile(const std::filesystem::path& path);

    // --- Backend::IConfig Overrides ---
    [[nodiscard]] bool has(std::string_view key) const noexcept override;
    [[nodiscard]] std::optional<std::string> getString(std::string_view key) const override;

    // --- Value-Based Sub-Node Navigation ---
    [[nodiscard]] std::optional<Configuration> get(std::string_view path) const;
    [[nodiscard]] std::vector<Configuration> children(std::string_view path = "") const;

    // --- Strongly-Typed Extraction (Primitives, Structs, Vectors) ---
    template <typename T>
    [[nodiscard]] std::optional<T> as() const
    {
        if (!m_node) {
            return std::nullopt;
        }
        auto val = Core::Serialization::Ir::fromIntermediate<T>(*m_node);
        if (val.has_value()) {
            return val;
        }
        // Fallback: If node is stored as a string or scalar, parse via Detail::parseValue
        if constexpr (Backend::Detail::isParsableScalarV<T>) {
            if (auto sv = m_node->asStringView()) {
                return Backend::Detail::parseValue<T>(*sv);
            }
        }
        return std::nullopt;
    }

    template <typename T>
    [[nodiscard]] T asOr(const T& fallback) const
    {
        return as<T>().value_or(fallback);
    }

    template <typename T>
    [[nodiscard]] std::optional<T> get(std::string_view path) const
    {
        auto sub = get(path);
        if (!sub) {
            return std::nullopt;
        }
        return sub->as<T>();
    }

    template <typename T>
    [[nodiscard]] T getOr(std::string_view path, const T& fallback) const
    {
        return get<T>(path).value_or(fallback);
    }

    // --- Programmatic Mutation (For Builders and Tests) ---
    void set(std::string key, std::string value);
    void set(std::string key, std::vector<std::string> values);

private:
    Configuration(std::shared_ptr<const Core::Serialization::Ir::Value> root,
        const Core::Serialization::Ir::Value* node);

    std::shared_ptr<const Core::Serialization::Ir::Value> m_root;
    const Core::Serialization::Ir::Value* m_node { nullptr };
};

// Convenient modern alias matching the design
using Config = Configuration;

} // namespace Core::Config
