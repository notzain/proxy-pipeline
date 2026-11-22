#include "ConditionExpressionParser.hpp"
#include "CompositeConditions.hpp"
#include "ConditionExpressionLexer.hpp"
#include "MetadataFieldCondition.hpp"
#include "PortCondition.hpp"
#include "ProtocolCondition.hpp"
#include "TextCondition.hpp"
#include "log/Log.hpp"
#include <array>
#include <optional>
#include <string>
#include <utility>

namespace Proxy::Handler {

namespace {

    using Token = Detail::ConditionToken;
    using TokenType = Detail::ConditionTokenType;

    struct OperatorMapping {
        TokenType token;
        FieldOperator op;
    };

    constexpr std::array<OperatorMapping, 6> FieldOperators { {
        { TokenType::EqualEqual, FieldOperator::Equal },
        { TokenType::ExclamationEqual, FieldOperator::NotEqual },
        { TokenType::LessThanOrEqual, FieldOperator::LessThanOrEqual },
        { TokenType::LessThan, FieldOperator::LessThan },
        { TokenType::GreaterThanOrEqual, FieldOperator::GreaterThanOrEqual },
        { TokenType::GreaterThan, FieldOperator::GreaterThan },
    } };

    class Parser {
    public:
        explicit Parser(std::string_view input)
            : m_lexer(input)
        {
            advance();
        }

        std::unique_ptr<IRouteCondition> parse()
        {
            auto expr = parseOr();
            if (m_current.type != TokenType::EndOfInput) {
                PROXY_LOG_ERROR("Unexpected token '{}' at end of expression", m_current.text);
                return nullptr;
            }
            return expr;
        }

    private:
        void advance()
        {
            m_current = m_lexer.nextToken();
        }

        bool match(TokenType type)
        {
            if (m_current.type == type) {
                advance();
                return true;
            }
            return false;
        }

        std::optional<int> parseIntArgOrEq()
        {
            if (match(TokenType::EqualEqual)) {
                if (m_current.type != TokenType::NumberLiteral) {
                    return std::nullopt;
                }
                const int val = std::stoi(m_current.text);
                advance();
                return val;
            }
            if (!match(TokenType::LParen) || m_current.type != TokenType::NumberLiteral) {
                return std::nullopt;
            }
            const int val = std::stoi(m_current.text);
            advance();
            if (!match(TokenType::RParen)) {
                return std::nullopt;
            }
            return val;
        }

        std::optional<std::string> parseSingleStringCall()
        {
            if (!match(TokenType::LParen) || m_current.type != TokenType::StringLiteral) {
                return std::nullopt;
            }
            std::string str = std::move(m_current.text);
            advance();
            if (!match(TokenType::RParen)) {
                return std::nullopt;
            }
            return str;
        }

        std::optional<FieldOperator> parseFieldOperator()
        {
            for (const auto& entry : FieldOperators) {
                if (match(entry.token)) {
                    return entry.op;
                }
            }
            return std::nullopt;
        }

        std::unique_ptr<IRouteCondition> parseOr()
        {
            auto left = parseAnd();
            if (!left) {
                return nullptr;
            }
            while (m_current.type == TokenType::Or) {
                advance();
                auto right = parseAnd();
                if (!right) {
                    return nullptr;
                }
                auto orCond = std::make_unique<OrCondition>();
                orCond->add(std::move(left));
                orCond->add(std::move(right));
                left = std::move(orCond);
            }
            return left;
        }

        std::unique_ptr<IRouteCondition> parseAnd()
        {
            auto left = parseUnary();
            if (!left) {
                return nullptr;
            }
            while (m_current.type == TokenType::And) {
                advance();
                auto right = parseUnary();
                if (!right) {
                    return nullptr;
                }
                auto andCond = std::make_unique<AndCondition>();
                andCond->add(std::move(left));
                andCond->add(std::move(right));
                left = std::move(andCond);
            }
            return left;
        }

        std::unique_ptr<IRouteCondition> parseUnary()
        {
            if (m_current.type == TokenType::Not) {
                advance();
                auto inner = parseUnary();
                return inner ? std::make_unique<NotCondition>(std::move(inner)) : nullptr;
            }
            return parsePrimary();
        }

        std::unique_ptr<IRouteCondition> parseMetadataCondition()
        {
            if (m_current.type != TokenType::Identifier) {
                PROXY_LOG_ERROR("Expected field name after 'metadata.'");
                return nullptr;
            }
            std::string fieldName = std::move(m_current.text);
            advance();

            const auto op = parseFieldOperator();
            if (!op) {
                PROXY_LOG_ERROR("Expected comparison operator after 'metadata.{}'", fieldName);
                return nullptr;
            }

            if (m_current.type == TokenType::NumberLiteral) {
                const int num = std::stoi(m_current.text);
                advance();
                return std::make_unique<MetadataFieldCondition>(
                    std::move(fieldName), *op, Core::Serialization::Ir::Value(num));
            }
            if (m_current.type == TokenType::StringLiteral) {
                std::string s = std::move(m_current.text);
                advance();
                return std::make_unique<MetadataFieldCondition>(
                    std::move(fieldName), *op, Core::Serialization::Ir::Value(std::move(s)));
            }

            PROXY_LOG_ERROR("Expected literal value after comparison operator for 'metadata.{}'", fieldName);
            return nullptr;
        }

        std::unique_ptr<IRouteCondition> parsePrimary()
        {
            if (m_current.type == TokenType::LParen) {
                advance();
                auto inner = parseOr();
                if (!inner || !match(TokenType::RParen)) {
                    PROXY_LOG_ERROR("Expected closing ')'");
                    return nullptr;
                }
                return inner;
            }

            if (m_current.type == TokenType::Identifier) {
                std::string id = std::move(m_current.text);
                advance();
                if (id == "metadata" && match(TokenType::Dot)) {
                    return parseMetadataCondition();
                }
                return parseFunctionOrComparison(id);
            }

            PROXY_LOG_ERROR("Unexpected token in primary expression: '{}'", m_current.text);
            return nullptr;
        }

        std::unique_ptr<IRouteCondition> parseContainsCall()
        {
            if (!match(TokenType::LParen) || m_current.type != TokenType::StringLiteral) {
                return nullptr;
            }
            std::string str = std::move(m_current.text);
            advance();

            std::size_t times = 1;
            if (match(TokenType::Comma)) {
                if (m_current.type != TokenType::NumberLiteral) {
                    return nullptr;
                }
                times = static_cast<std::size_t>(std::stoul(m_current.text));
                advance();
            }
            if (!match(TokenType::RParen)) {
                return nullptr;
            }
            return std::make_unique<TextCondition>(std::move(str), TextMatchMode::Contains, times);
        }

        std::unique_ptr<IRouteCondition> parseFunctionOrComparison(const std::string& name)
        {
            if (name == "port") {
                const auto p = parseIntArgOrEq();
                return p ? std::make_unique<PortCondition>(static_cast<std::uint16_t>(*p)) : nullptr;
            }
            if (name == "protocol") {
                const auto p = parseIntArgOrEq();
                return p ? std::make_unique<ProtocolCondition>(Backend::ProtocolId { static_cast<std::uint8_t>(*p) }) : nullptr;
            }
            if (name == "prefix") {
                auto s = parseSingleStringCall();
                return s ? std::make_unique<TextCondition>(std::move(*s), TextMatchMode::Prefix, 1) : nullptr;
            }
            if (name == "exact") {
                auto s = parseSingleStringCall();
                return s ? std::make_unique<TextCondition>(std::move(*s), TextMatchMode::Exact, 1) : nullptr;
            }
            if (name == "contains") {
                return parseContainsCall();
            }
            if (name == "fallback" || name == "default") {
                return std::make_unique<TextCondition>("", TextMatchMode::Contains, 0);
            }

            PROXY_LOG_ERROR("Unknown condition function/keyword: '{}'", name);
            return nullptr;
        }

        Detail::ConditionExpressionLexer m_lexer;
        Token m_current;
    };

} // namespace

std::unique_ptr<IRouteCondition> ConditionExpressionParser::parse(std::string_view expr)
{
    Parser parser(expr);
    return parser.parse();
}

} // namespace Proxy::Handler
