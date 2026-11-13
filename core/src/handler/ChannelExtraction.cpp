#include "core/handler/ChannelExtraction.hpp"
#include "core/config/ConfigReader.hpp"

namespace Core::Handler::Detail {

std::vector<std::string> extractChannels(const Backend::IConfig& config, std::string_view key)
{
    if (key.empty()) {
        return { };
    }

    // 1. Try typed vector extraction (from JSON/array Ir::Value)
    if (auto vec = Config::get<std::vector<std::string>>(config, key)) {
        return std::move(*vec);
    }

    // 2. Inspect child nodes (e.g. if set via config.set("key.0", ...))
    auto children = config.getChildren(key);
    if (!children.empty()) {
        std::vector<std::string> result;
        result.reserve(children.size());
        for (const auto& child : children) {
            if (child) {
                if (auto s = child->getString("")) {
                    result.emplace_back(*s);
                }
            }
        }
        if (!result.empty()) {
            return result;
        }
    }

    return { };
}

} // namespace Core::Handler::Detail
