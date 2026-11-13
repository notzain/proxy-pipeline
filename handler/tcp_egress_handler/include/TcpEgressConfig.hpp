#pragma once

#include "core/config/ConfigItem.hpp"
#include "core/config/ConfigSection.hpp"
#include <cstdint>
#include <string>

namespace Proxy::Handler {

/**
 * @brief Strongly-typed configuration section for TcpEgressHandler.
 */
struct TcpEgressConfig : public Core::Config::ConfigSection {
    Core::Config::ConfigItem<std::string> destHost { this, "egress.dest_host", "127.0.0.1" };
    Core::Config::ConfigItem<int> destPort { this, "egress.dest_port", 9200 };
    Core::Config::ConfigItem<std::string> framing { this, "egress.framing", "preserve" };
    Core::Config::ConfigItem<std::string> delimiter { this, "egress.delimiter", "\n" };
    Core::Config::ConfigItem<int> lengthBytes { this, "egress.length_bytes", 4 };
    Core::Config::ConfigItem<std::string> lengthEndian { this, "egress.length_endian", "big" };
    Core::Config::ConfigItem<bool> lengthIncludesPrefix { this, "egress.length_includes_prefix", false };
    Core::Config::ConfigItem<int> bufferSize { this, "egress.buffer_size", 8 * 1024 * 1024 };
};

} // namespace Proxy::Handler
