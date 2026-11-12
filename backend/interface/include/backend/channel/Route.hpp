#pragma once

#include <string>
#include <vector>

namespace Backend {

/**
 * @brief Simple specification struct defining upstream input channels and downstream output channels.
 *
 * Compatible with C++17 and C++20 aggregate initialization.
 */
struct Route {
    std::vector<std::string> inputs { };
    std::vector<std::string> outputs { };
};

} // namespace Backend
