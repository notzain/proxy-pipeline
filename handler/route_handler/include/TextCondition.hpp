#pragma once

#include "IRouteCondition.hpp"
#include "core/serialization/TypeTraits.hpp"
#include <array>
#include <cstddef>
#include <string>

namespace Proxy::Handler {

/**
 * @brief Mode of text condition inspection.
 */
enum class TextMatchMode {
    Contains,
    Prefix,
    Exact
};

} // namespace Proxy::Handler

namespace Core::Serialization {

template <>
struct EnumTraits<Proxy::Handler::TextMatchMode> {
    static constexpr auto entries()
    {
        return std::array {
            Core::Serialization::enumEntry("contains", Proxy::Handler::TextMatchMode::Contains),
            Core::Serialization::enumEntry("prefix", Proxy::Handler::TextMatchMode::Prefix),
            Core::Serialization::enumEntry("exact", Proxy::Handler::TextMatchMode::Exact)
        };
    }
};

} // namespace Core::Serialization

namespace Proxy::Handler {

/**
 * @brief Condition inspecting payload text content.
 */
class TextCondition : public IRouteCondition {
public:
    TextCondition(std::string pattern, TextMatchMode mode = TextMatchMode::Contains, std::size_t minTimes = 1);

    [[nodiscard]] bool matches(const Backend::MessageView& message) const noexcept override;
    [[nodiscard]] std::unique_ptr<IRouteCondition> clone() const override;

    [[nodiscard]] const std::string& pattern() const noexcept;
    [[nodiscard]] TextMatchMode mode() const noexcept;
    [[nodiscard]] std::size_t minTimes() const noexcept;

    /**
     * @brief Fluent builder chaining for minimum occurrence count.
     */
    TextCondition& times(std::size_t count) noexcept;

private:
    std::string m_pattern;
    TextMatchMode m_mode;
    std::size_t m_minTimes { 1 };
};

} // namespace Proxy::Handler
