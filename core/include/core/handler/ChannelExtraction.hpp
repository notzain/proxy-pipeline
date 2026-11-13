#pragma once

#include "backend/IConfig.hpp"
#include <string>
#include <string_view>
#include <vector>

namespace Core::Handler::Detail {

/**
 * @brief Extracts an array of channel names for a given configuration key.
 *
 * Supports typed vector deserialization and hierarchical child nodes.
 * Does not provide legacy fallbacks.
 *
 * @param config Configuration store to read from.
 * @param key Configuration key (e.g. "input_channels" or "output_channels").
 * @return std::vector<std::string> Extracted channel names, or empty if not present.
 */
std::vector<std::string> extractChannels(const Backend::IConfig& config, std::string_view key);

} // namespace Core::Handler::Detail
