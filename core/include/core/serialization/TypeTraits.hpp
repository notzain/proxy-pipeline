#pragma once

#include "common/compat/TypeTraits.hpp"
#include <array>
#include <optional>
#include <string_view>
#include <tuple>
#include <type_traits>

namespace Core::Serialization {

/**
 * @brief Represents a named member of a struct (field/element).
 */
template <typename ClassType, typename MemberType>
struct FieldDescriptor {
    std::string_view name;
    MemberType ClassType::* memberPtr;
};

/**
 * @brief Helper to construct a FieldDescriptor with template deduction.
 */
template <typename ClassType, typename MemberType>
constexpr auto field(std::string_view name, MemberType ClassType::* memberPtr)
{
    return FieldDescriptor<ClassType, MemberType> { name, memberPtr };
}

/**
 * @brief Universal customization point for type reflection.
 *
 * Specialize this struct for your custom POD types without modifying the struct itself:
 *
 * template <>
 * struct Core::Serialization::TypeTraits<MyPod> {
 *     static constexpr auto fields() {
 *         return std::make_tuple(
 *             Core::Serialization::field("foo", &MyPod::foo),
 *             Core::Serialization::field("id", &MyPod::id)
 *         );
 *     }
 * };
 */
template <typename T, typename = void>
struct TypeTraits { };

template <typename T, typename = void>
struct HasFieldsHelper : std::false_type { };

template <typename T>
struct HasFieldsHelper<T, std::void_t<decltype(TypeTraits<Common::Compat::remove_cvref_t<T>>::fields())>> : std::true_type { };

template <typename T>
inline constexpr bool HasFields = HasFieldsHelper<T>::value;

template <typename T>
inline constexpr bool ReflectedType = HasFields<T>;

/**
 * @brief Represents a named enum entry mapping a string view to an enum constant.
 */
template <typename EnumType>
struct EnumEntry {
    std::string_view name;
    EnumType value;
};

/**
 * @brief Helper to construct an EnumEntry with template deduction.
 */
template <typename EnumType>
constexpr auto enumEntry(std::string_view name, EnumType value)
{
    return EnumEntry<EnumType> { name, value };
}

/**
 * @brief Customization point for enum reflection and bidirectional string conversion.
 *
 * Specialize this struct for your enum types:
 *
 * template <>
 * struct Core::Serialization::EnumTraits<MyEnum> {
 *     static constexpr auto entries() {
 *         return std::array{
 *             Core::Serialization::enumEntry("foo", MyEnum::Foo),
 *             Core::Serialization::enumEntry("bar", MyEnum::Bar)
 *         };
 *     }
 * };
 */
template <typename T, typename = void>
struct EnumTraits { };

template <typename T, typename = void>
struct HasEnumEntriesHelper : std::false_type { };

template <typename T>
struct HasEnumEntriesHelper<T, std::void_t<decltype(EnumTraits<Common::Compat::remove_cvref_t<T>>::entries())>> : std::true_type { };

template <typename T>
inline constexpr bool HasEnumEntries = HasEnumEntriesHelper<T>::value;

template <typename T>
inline constexpr bool ReflectedEnum = HasEnumEntries<T>;

/**
 * @brief Converts a reflected enum value to its registered string representation.
 */
template <typename EnumType, std::enable_if_t<std::is_enum_v<Common::Compat::remove_cvref_t<EnumType>>, int> = 0>
[[nodiscard]] constexpr std::optional<std::string_view> toString(EnumType value) noexcept
{
    using CleanE = Common::Compat::remove_cvref_t<EnumType>;
    if constexpr (ReflectedEnum<CleanE>) {
        constexpr auto entries = EnumTraits<CleanE>::entries();
        for (const auto& entry : entries) {
            if (entry.value == value) {
                return entry.name;
            }
        }
    }
    return std::nullopt;
}

/**
 * @brief Converts a string name to its corresponding reflected enum value.
 */
template <typename EnumType>
[[nodiscard]] constexpr std::optional<EnumType> toEnum(std::string_view name) noexcept
{
    using CleanE = Common::Compat::remove_cvref_t<EnumType>;
    if constexpr (ReflectedEnum<CleanE>) {
        constexpr auto entries = EnumTraits<CleanE>::entries();
        for (const auto& entry : entries) {
            if (entry.name == name) {
                return entry.value;
            }
        }
    }
    return std::nullopt;
}

} // namespace Core::Serialization

namespace Proxy::Log {

template <typename T, typename Enable>
struct FieldTraits;

template <typename T>
struct FieldTraits<T, std::enable_if_t<::Core::Serialization::HasFields<T>>> {
    static constexpr auto fields()
    {
        return ::Core::Serialization::TypeTraits<Common::Compat::remove_cvref_t<T>>::fields();
    }
};

} // namespace Proxy::Log
