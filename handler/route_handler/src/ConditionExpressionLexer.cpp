#include "ConditionExpressionLexer.hpp"
#include <array>
#include <cctype>
#include <utility>

namespace Proxy::Handler::Detail {

namespace {

    struct FixedTokenEntry {
        std::string_view literal;
        ConditionTokenType type;
    };

    constexpr std::array<FixedTokenEntry, 13> TwoAndSingleCharTokens { {
        { "!=", ConditionTokenType::ExclamationEqual },
        { "<=", ConditionTokenType::LessThanOrEqual },
        { ">=", ConditionTokenType::GreaterThanOrEqual },
        { "&&", ConditionTokenType::And },
        { "||", ConditionTokenType::Or },
        { "==", ConditionTokenType::EqualEqual },
        { "(", ConditionTokenType::LParen },
        { ")", ConditionTokenType::RParen },
        { ",", ConditionTokenType::Comma },
        { ".", ConditionTokenType::Dot },
        { "<", ConditionTokenType::LessThan },
        { ">", ConditionTokenType::GreaterThan },
        { "!", ConditionTokenType::Not },
    } };

    char unescapeChar(char esc, char quote) noexcept
    {
        switch (esc) {
        case 'n':
            return '\n';
        case 'r':
            return '\r';
        case 't':
            return '\t';
        case '\\':
            return '\\';
        default:
            return (esc == quote) ? quote : '\0';
        }
    }

} // namespace

ConditionExpressionLexer::ConditionExpressionLexer(std::string_view input) noexcept
    : m_input(input)
{
}

ConditionToken ConditionExpressionLexer::nextToken()
{
    skipWhitespace();
    if (m_pos >= m_input.size()) {
        return { ConditionTokenType::EndOfInput, "" };
    }

    const std::string_view remaining = m_input.substr(m_pos);
    for (const auto& entry : TwoAndSingleCharTokens) {
        if (remaining.size() >= entry.literal.size()
            && remaining.substr(0, entry.literal.size()) == entry.literal) {
            m_pos += entry.literal.size();
            return { entry.type, std::string(entry.literal) };
        }
    }

    const char c = m_input[m_pos];
    if (c == '"' || c == '\'') {
        return lexString(c);
    }
    if (std::isdigit(static_cast<unsigned char>(c))) {
        return lexNumber();
    }
    if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
        return lexIdentifier();
    }

    ++m_pos;
    return { ConditionTokenType::Invalid, std::string(1, c) };
}

void ConditionExpressionLexer::skipWhitespace() noexcept
{
    while (m_pos < m_input.size() && std::isspace(static_cast<unsigned char>(m_input[m_pos]))) {
        ++m_pos;
    }
}

ConditionToken ConditionExpressionLexer::lexString(char quote)
{
    ++m_pos; // skip opening quote
    std::string result;
    while (m_pos < m_input.size()) {
        const char ch = m_input[m_pos++];
        if (ch == quote) {
            return { ConditionTokenType::StringLiteral, std::move(result) };
        }
        if (ch == '\\' && m_pos < m_input.size()) {
            const char esc = m_input[m_pos++];
            const char unescaped = unescapeChar(esc, quote);
            if (unescaped != '\0') {
                result += unescaped;
            } else {
                result += '\\';
                result += esc;
            }
            continue;
        }
        result += ch;
    }
    return { ConditionTokenType::Invalid, "Unterminated string" };
}

ConditionToken ConditionExpressionLexer::lexNumber()
{
    const std::size_t start = m_pos;
    while (m_pos < m_input.size() && std::isdigit(static_cast<unsigned char>(m_input[m_pos]))) {
        ++m_pos;
    }
    return { ConditionTokenType::NumberLiteral, std::string(m_input.substr(start, m_pos - start)) };
}

ConditionToken ConditionExpressionLexer::lexIdentifier()
{
    const std::size_t start = m_pos;
    while (m_pos < m_input.size()
        && (std::isalnum(static_cast<unsigned char>(m_input[m_pos])) || m_input[m_pos] == '_')) {
        ++m_pos;
    }
    const std::string_view word = m_input.substr(start, m_pos - start);
    if (word == "and") {
        return { ConditionTokenType::And, "and" };
    }
    if (word == "or") {
        return { ConditionTokenType::Or, "or" };
    }
    if (word == "not") {
        return { ConditionTokenType::Not, "not" };
    }
    return { ConditionTokenType::Identifier, std::string(word) };
}

} // namespace Proxy::Handler::Detail
