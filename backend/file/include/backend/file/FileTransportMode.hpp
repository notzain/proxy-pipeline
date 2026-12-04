#pragma once

#include <cstdint>

namespace Proxy::Backend::File {

/**
 * @brief On-disk framing mode for FileBackend channels.
 *
 * Modes are strictly separated per channel directory:
 * - `File`: One raw file (`.dat`) per message; any non-hidden regular file in the directory is a single message.
 * - `Batch`: Packed `PXSG` segment files (`.seg`) containing N length-prefixed messages, written with `writev()`.
 */
enum class FileTransportMode : std::uint8_t {
    File,
    Batch
};

} // namespace Proxy::Backend::File
