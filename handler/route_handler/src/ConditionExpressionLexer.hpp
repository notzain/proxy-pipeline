#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace Proxy::Handler::Detail {

/**
 * @brief Token kinds produced by ConditionExpressionLexer.
 */
enum class ConditionTokenType {
    Identifier,
    StringLiteral,
    NumberLiteral,
    And,
    Or,
    Not,
    EqualEqual,
    ExclamationEqual,
    LessThan,
    LessThanOrEqual,
    GreaterThan,
    GreaterThanOrEqual,
    LParen,
    RParen,
    Comma,
    Dot,
    EndOfInput,
    Invalid
};

/**
 * @brief Single lexical token from a route condition expression.
 */
struct ConditionToken {
    ConditionTokenType type { ConditionTokenType::Invalid };
    std::string text;
};

/**
 * @brief Lexical scanner for route condition expressions.
 */
class ConditionExpressionLexer {
public:
    explicit ConditionExpressionLexer(std::string_view input) noexcept;

    /**
     * @brief Advances and returns the next token from the input stream.
     */
    ConditionToken nextToken();

private:
    void skipWhitespace() noexcept;
    ConditionToken lexString(char quote);
    ConditionToken lexNumber();
    ConditionToken lexIdentifier();

    std::string_view m_input;
    std::size_t m_pos { 0 };
};

} // namespace Proxy::Handler::Detail
