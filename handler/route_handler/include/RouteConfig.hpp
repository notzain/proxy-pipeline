#pragma once

#include "CompositeConditions.hpp"
#include "ConditionExpressionParser.hpp"
#include "LuaCondition.hpp"
#include "MetadataFieldCondition.hpp"
#include "PortCondition.hpp"
#include "ProtocolCondition.hpp"
#include "RouteAction.hpp"
#include "RouteRule.hpp"
#include "TextCondition.hpp"
#include "core/config/ConfigItem.hpp"
#include "core/config/ConfigSection.hpp"
#include "core/config/Configuration.hpp"
#include "log/Log.hpp"
#include <fmt/format.h>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace Proxy::Handler {

/**
 * @brief Structured configuration for an individual route rule.
 */
struct RouteRuleConfig {
    std::string name;
    std::string type { "contains" };
    std::string pattern;
    std::string target;
    RouteActionType actionType { RouteActionType::Forward };
    std::string rejectReason;
    std::string expr;
    std::string script;
    std::string field;
    FieldOperator op { FieldOperator::Equal };
    int rejectErrorCode { 400 };
    int numericValue { 0 };
    int times { 1 };

    static constexpr std::string_view KeySuffixType { "type" };
    static constexpr std::string_view KeySuffixPattern { "pattern" };
    static constexpr std::string_view KeySuffixTarget { "target" };
    static constexpr std::string_view KeySuffixValue { "value" };
    static constexpr std::string_view KeySuffixTimes { "times" };
    static constexpr std::string_view KeySuffixAction { "action" };
    static constexpr std::string_view KeySuffixRejectReason { "reason" };
    static constexpr std::string_view KeySuffixRejectErrorCode { "error_code" };
    static constexpr std::string_view KeySuffixExpr { "expr" };
    static constexpr std::string_view KeySuffixScript { "script" };
    static constexpr std::string_view KeySuffixField { "field" };
    static constexpr std::string_view KeySuffixOp { "op" };

    /**
     * @brief Constructs a RouteRuleConfig from the given prefix and configuration store.
     * @return RouteRuleConfig, or std::nullopt if the rule configuration is malformed.
     */
    static std::optional<RouteRuleConfig> fromPrefix(std::string_view ruleName,
        std::string_view prefix,
        const Core::Config::Configuration& config)
    {
        RouteRuleConfig rule;
        rule.name = std::string(ruleName);
        rule.expr = config.getOr<std::string>(fmt::format("{}{}", prefix, KeySuffixExpr), "");
        rule.script = config.getOr<std::string>(fmt::format("{}{}", prefix, KeySuffixScript), "");
        rule.type = config.getOr<std::string>(fmt::format("{}{}", prefix, KeySuffixType), "contains");
        rule.field = config.getOr<std::string>(fmt::format("{}{}", prefix, KeySuffixField), "");

        auto opStr = config.getOr<std::string>(fmt::format("{}{}", prefix, KeySuffixOp), "==");
        auto parsedOp = Core::Serialization::toEnum<FieldOperator>(opStr);
        if (!parsedOp) {
            return std::nullopt;
        }
        rule.op = *parsedOp;

        rule.pattern = config.getOr<std::string>(fmt::format("{}{}", prefix, KeySuffixPattern), "");
        rule.target = config.getOr<std::string>(fmt::format("{}{}", prefix, KeySuffixTarget), "");

        auto actionStr = config.getOr<std::string>(fmt::format("{}{}", prefix, KeySuffixAction), "forward");
        auto parsedAction = Core::Serialization::toEnum<RouteActionType>(actionStr);
        if (!parsedAction) {
            return std::nullopt;
        }
        rule.actionType = *parsedAction;

        rule.rejectReason = config.getOr<std::string>(fmt::format("{}{}", prefix, KeySuffixRejectReason), "Message rejected by route rule");
        rule.rejectErrorCode = config.getOr<int>(fmt::format("{}{}", prefix, KeySuffixRejectErrorCode), 400);
        rule.numericValue = config.getOr<int>(fmt::format("{}{}", prefix, KeySuffixValue), 0);
        rule.times = config.getOr<int>(fmt::format("{}{}", prefix, KeySuffixTimes), 1);
        return rule;
    }

    /**
     * @brief Builds a RouteRule from this parsed configuration.
     */
    [[nodiscard]] RouteRule toRouteRule() const
    {
        std::unique_ptr<IRouteCondition> condition;

        RouteAction action = (actionType == RouteActionType::Reject)
            ? RouteAction::reject(rejectReason, rejectErrorCode)
            : RouteAction::forward(target);

        // If an inline expression string (expr) is present, parse it.
        // Never silently fall back to a catch-all TextCondition on parse failure.
        if (!expr.empty()) {
            condition = ConditionExpressionParser::parse(expr);
            if (!condition) {
                PROXY_LOG_ERROR("Failed to parse route rule '{}' expression '{}'; rule disabled", name, expr);
                return RouteRule(nullptr, std::move(action));
            }
        }

        // If a Lua script snippet is specified, create LuaCondition
        if (!script.empty() || type == "lua") {
            condition = std::make_unique<LuaCondition>(script.empty() ? pattern : script);
        }

        // Fallback to legacy/individual fields if expr was omitted
        if (!condition) {
            if (type == "prefix") {
                condition = std::make_unique<TextCondition>(pattern, TextMatchMode::Prefix, 1);
            } else if (type == "exact") {
                condition = std::make_unique<TextCondition>(pattern, TextMatchMode::Exact, 1);
            } else if (type == "client_port" || type == "port") {
                condition = std::make_unique<PortCondition>(static_cast<std::uint16_t>(numericValue));
            } else if (type == "metadata_field" || type == "field") {
                Core::Serialization::Ir::Value val = pattern.empty()
                    ? Core::Serialization::Ir::Value(numericValue)
                    : Core::Serialization::Ir::Value(pattern);

                condition = std::make_unique<MetadataFieldCondition>(field, op, std::move(val));
            } else if (type == "protocol") {
                condition = std::make_unique<ProtocolCondition>(Backend::ProtocolId { static_cast<std::uint8_t>(numericValue) });
            } else if (type == "default" || type == "fallback") {
                condition = std::make_unique<TextCondition>("", TextMatchMode::Contains, 0);
            } else {
                // default contains (with optional times)
                condition = std::make_unique<TextCondition>(pattern, TextMatchMode::Contains, times > 0 ? static_cast<std::size_t>(times) : 1);
            }
        }

        return RouteRule(std::move(condition), std::move(action));
    }
};

/**
 * @brief Strongly-typed configuration section for RouteHandler.
 */
struct RouteHandlerConfig : public Core::Config::ConfigSection {
    Core::Config::ConfigItem<std::string> defaultOutputChannel { this, "route.default_output", "" };
    Core::Config::ConfigItem<std::string> rulesCsv { this, "route.rules", "" };

    std::vector<RouteRuleConfig> rules;

    /**
     * @brief Parses top-level config items and expands dynamic rule sub-configurations.
     */
    bool loadRules(const Core::Config::Configuration& config)
    {
        if (!load(config)) {
            return false;
        }

        rules.clear();

        // Check if rules are provided as structured array/children: "route.rules" or "rules"
        auto ruleNodes = config.children("route.rules");
        if (ruleNodes.empty()) {
            ruleNodes = config.children("rules");
        }

        if (!ruleNodes.empty()) {
            for (const auto& node : ruleNodes) {
                RouteRuleConfig rule;
                rule.name = node.getOr<std::string>("name", "");
                rule.expr = node.getOr<std::string>("expr", node.getOr<std::string>("expression", ""));
                rule.script = node.getOr<std::string>("script", "");
                rule.type = node.getOr<std::string>("type", "contains");
                rule.field = node.getOr<std::string>("field", "");

                auto opStr = node.getOr<std::string>("op", "==");
                auto parsedOp = Core::Serialization::toEnum<FieldOperator>(opStr);
                if (!parsedOp) {
                    continue; // Skip malformed rule
                }
                rule.op = *parsedOp;

                rule.pattern = node.getOr<std::string>("pattern", "");
                rule.target = node.getOr<std::string>("target", "");

                auto actionStr = node.getOr<std::string>("action", node.getOr<std::string>("action_type", "forward"));
                auto parsedAction = Core::Serialization::toEnum<RouteActionType>(actionStr);
                if (!parsedAction) {
                    continue; // Skip malformed rule
                }
                rule.actionType = *parsedAction;

                rule.rejectReason = node.getOr<std::string>("reason", node.getOr<std::string>("reject_reason", "Message rejected by route rule"));
                rule.rejectErrorCode = node.getOr<int>("error_code", node.getOr<int>("reject_error_code", 400));
                rule.numericValue = node.getOr<int>("value", 0);
                rule.times = node.getOr<int>("times", 1);
                rules.push_back(std::move(rule));
            }
            return true;
        }

        // Fallback for comma-separated rule list if provided
        std::string_view namesView(rulesCsv.value());
        std::size_t start = 0;

        while (start < namesView.size()) {
            auto pos = namesView.find(',', start);
            auto name = namesView.substr(start, pos == std::string_view::npos ? pos : pos - start);
            start = (pos == std::string_view::npos) ? namesView.size() : pos + 1;

            if (name.empty()) {
                continue;
            }

            auto prefix = fmt::format("route.rule.{}.", name);
            if (auto maybeRule = RouteRuleConfig::fromPrefix(name, prefix, config)) {
                rules.push_back(std::move(*maybeRule));
            }
        }

        return true;
    }
};

} // namespace Proxy::Handler
