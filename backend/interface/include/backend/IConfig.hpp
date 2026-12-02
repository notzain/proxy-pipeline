#pragma once

#include "common/compat/TypeTraits.hpp"
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Backend {

namespace Detail {

    std::optional<std::string> parseString(std::string_view str);
    std::optional<bool> parseBool(std::string_view str);

    std::optional<int8_t> parseInt8(std::string_view str);
    std::optional<uint8_t> parseUint8(std::string_view str);
    std::optional<int16_t> parseInt16(std::string_view str);
    std::optional<uint16_t> parseUint16(std::string_view str);
    std::optional<int32_t> parseInt32(std::string_view str);
    std::optional<uint32_t> parseUint32(std::string_view str);
    std::optional<int64_t> parseInt64(std::string_view str);
    std::optional<uint64_t> parseUint64(std::string_view str);

    std::optional<float> parseFloat(std::string_view str);
    std::optional<double> parseDouble(std::string_view str);

    template <typename T>
    inline constexpr bool isParsableScalarV = std::is_same_v<Common::Compat::remove_cvref_t<T>, std::string> || std::is_same_v<Common::Compat::remove_cvref_t<T>, bool> || std::is_integral_v<Common::Compat::remove_cvref_t<T>> || std::is_floating_point_v<Common::Compat::remove_cvref_t<T>>;

    template <typename T>
    std::optional<T> parseValue(std::string_view str)
    {
        using CleanT = Common::Compat::remove_cvref_t<T>;
        if constexpr (std::is_same_v<CleanT, std::string>) {
            return parseString(str);
        } else if constexpr (std::is_same_v<CleanT, std::string_view>) {
            static_assert(sizeof(CleanT) == 0, "IConfig::get<std::string_view>() would return a dangling view; use std::string");
        } else if constexpr (std::is_same_v<CleanT, bool>) {
            return parseBool(str);
        } else if constexpr (std::is_integral_v<CleanT>) {
            if constexpr (std::is_signed_v<CleanT>) {
                if constexpr (sizeof(CleanT) == 1) {
                    if (auto v = parseInt8(str)) {
                        return static_cast<CleanT>(*v);
                    }
                    return std::nullopt;
                } else if constexpr (sizeof(CleanT) == 2) {
                    if (auto v = parseInt16(str)) {
                        return static_cast<CleanT>(*v);
                    }
                    return std::nullopt;
                } else if constexpr (sizeof(CleanT) == 4) {
                    if (auto v = parseInt32(str)) {
                        return static_cast<CleanT>(*v);
                    }
                    return std::nullopt;
                } else if constexpr (sizeof(CleanT) == 8) {
                    if (auto v = parseInt64(str)) {
                        return static_cast<CleanT>(*v);
                    }
                    return std::nullopt;
                } else {
                    static_assert(sizeof(CleanT) == 0, "Unsupported signed integral width");
                }
            } else {
                if constexpr (sizeof(CleanT) == 1) {
                    if (auto v = parseUint8(str)) {
                        return static_cast<CleanT>(*v);
                    }
                    return std::nullopt;
                } else if constexpr (sizeof(CleanT) == 2) {
                    if (auto v = parseUint16(str)) {
                        return static_cast<CleanT>(*v);
                    }
                    return std::nullopt;
                } else if constexpr (sizeof(CleanT) == 4) {
                    if (auto v = parseUint32(str)) {
                        return static_cast<CleanT>(*v);
                    }
                    return std::nullopt;
                } else if constexpr (sizeof(CleanT) == 8) {
                    if (auto v = parseUint64(str)) {
                        return static_cast<CleanT>(*v);
                    }
                    return std::nullopt;
                } else {
                    static_assert(sizeof(CleanT) == 0, "Unsupported unsigned integral width");
                }
            }
        } else if constexpr (std::is_same_v<CleanT, float>) {
            return parseFloat(str);
        } else if constexpr (std::is_same_v<CleanT, double>) {
            return parseDouble(str);
        } else {
            static_assert(sizeof(CleanT) == 0, "Unsupported configuration value type");
        }
    }

} // namespace Detail

/**
 * @brief Abstract configuration interface for components, backends, and vendor adapters.
 */
class IConfig {
public:
    virtual ~IConfig() = default;

    /**
     * @brief Raw string lookup implemented by the underlying configuration store.
     *
     * @param key Identifier or dot-separated path for the configuration setting.
     * @return std::optional<std::string> Value if present, std::nullopt otherwise.
     */
    [[nodiscard]] virtual std::optional<std::string> getString(std::string_view key) const = 0;

    /**
     * @brief Checks if a key or dot-separated path exists in the configuration store.
     *
     * @param key Identifier or dot-separated path for the configuration setting.
     * @return true If present.
     * @return false Otherwise.
     */
    [[nodiscard]] virtual bool has(std::string_view key) const
    {
        return getString(key).has_value();
    }

    /**
     * @brief Templated getter returning typed value if present and convertible.
     *
     * Supported types include: bool, integer types (int, uint16_t, int64_t, etc.),
     * floating-point types (float, double), std::string, and std::string_view.
     *
     * @tparam T Desired target type.
     * @param key Identifier or dot-separated path for the configuration setting.
     * @return std::optional<T> Parsed value if present and valid, std::nullopt otherwise.
     */
    template <typename T>
    [[nodiscard]] std::optional<T> get(std::string_view key) const
    {
        auto raw = getString(key);
        if (!raw) {
            return std::nullopt;
        }
        return Detail::parseValue<T>(*raw);
    }

    /**
     * @brief Templated getter returning typed value or a provided fallback default.
     *
     * @tparam T Desired target type.
     * @param key Identifier or dot-separated path for the configuration setting.
     * @param defaultValue Fallback value returned if key is missing or parsing fails.
     * @return T Parsed value or defaultValue.
     */
    template <typename T>
    [[nodiscard]] T getOr(std::string_view key, const T& defaultValue) const
    {
        return get<T>(key).value_or(defaultValue);
    }
};

} // namespace Backend
