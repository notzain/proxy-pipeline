#pragma once

#include "backend/channel/IOutputChannel.hpp"
#include "common/compat/Span.hpp"
#include "common/io/UniqueFd.hpp"
#include "core/net/framing/IFramingEncoder.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace Core::Net {

/**
 * @brief Standalone TCP message transmission channel implementing Backend::IOutputChannel.
 *
 * Connects to an external TCP destination host and port and transmits messages
 * using an optional IFramingEncoder (or raw passthrough if encoder is null).
 */
class TcpOutputChannel : public ::Backend::IOutputChannel {
public:
    /**
     * @brief Constructs a TCP output channel.
     *
     * @param name Logical channel name.
     * @param host Destination IP or hostname.
     * @param port Destination TCP port.
     * @param encoder Optional framing encoder (if null, raw payload bytes are transmitted).
     * @param sendBufferSize Socket send buffer size.
     */
    TcpOutputChannel(
        std::string name,
        std::string host,
        std::uint16_t port,
        std::unique_ptr<Framing::IFramingEncoder> encoder = nullptr,
        std::size_t sendBufferSize = 8 * 1024 * 1024);

    ~TcpOutputChannel() override;

    TcpOutputChannel(const TcpOutputChannel&) = delete;
    TcpOutputChannel& operator=(const TcpOutputChannel&) = delete;
    TcpOutputChannel(TcpOutputChannel&&) noexcept;
    TcpOutputChannel& operator=(TcpOutputChannel&&) noexcept;

    using ::Backend::IOutputChannel::send;
    using ::Backend::IOutputChannel::sendBatch;

    bool send(Common::Compat::span<const std::byte> message) override;
    std::size_t sendBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages) override;

    [[nodiscard]] int getNativeSocket() const noexcept;
    [[nodiscard]] const std::string& getHost() const noexcept;
    [[nodiscard]] std::uint16_t getPort() const noexcept;
    [[nodiscard]] bool isConnected() const noexcept;

private:
    bool ensureConnectedLocked();
    bool sendAllLocked(const std::byte* dataPtr, std::size_t totalBytes, bool& brokenPipe);

    std::string m_host;
    std::uint16_t m_port;
    std::size_t m_sendBufferSize;
    Common::Io::UniqueFd m_socketFd;
    std::unique_ptr<Framing::IFramingEncoder> m_encoder;
    std::unique_ptr<std::mutex> m_mutex;
};

} // namespace Core::Net
