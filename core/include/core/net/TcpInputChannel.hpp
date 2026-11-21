#pragma once

#include "backend/channel/IInputChannel.hpp"
#include "backend/memory/StagedPoolWindow.hpp"
#include "common/compat/Span.hpp"
#include "common/io/UniqueFd.hpp"
#include "common/memory/BufferPool.hpp"
#include "common/net/ReceiveResult.hpp"
#include "core/net/TcpMetadata.hpp"
#include "core/net/framing/IFramingParser.hpp"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace Core::Net {

/**
 * @brief Standalone TCP message reception channel implementing Backend::IInputChannel.
 *
 * Listens on an IP address and TCP port, accepts incoming client connections,
 * accumulates stream bytes into an IFramingParser, and delivers framed discrete messages.
 */
class TcpInputChannel : public ::Backend::IInputChannel {
public:
    using Timeout = ::Backend::IInputChannel::Timeout;

    /**
     * @brief Constructs a TCP input channel with custom framing parser.
     *
     * @param name Logical channel name.
     * @param host IP address or hostname to bind to.
     * @param port TCP port to listen on.
     * @param parser Framing parser instance (defaults to AutoFramingParser if null).
     * @param receiveBufferSize Socket receive buffer size.
     */
    TcpInputChannel(
        std::string name,
        std::string host,
        std::uint16_t port,
        std::unique_ptr<Framing::IFramingParser> parser = nullptr,
        std::size_t receiveBufferSize = 8 * 1024 * 1024,
        std::shared_ptr<Common::Memory::BufferPool> pool = nullptr);

    ~TcpInputChannel() override;

    TcpInputChannel(const TcpInputChannel&) = delete;
    TcpInputChannel& operator=(const TcpInputChannel&) = delete;
    TcpInputChannel(TcpInputChannel&&) noexcept;
    TcpInputChannel& operator=(TcpInputChannel&&) noexcept;

    Common::Net::BytesResult receiveFrame(::Backend::IngressFrame& frame, Timeout timeout) override;

    Common::Net::BatchResult receiveBatch(
        Common::Compat::span<::Backend::IngressFrame> frames,
        Timeout timeout) override;

    [[nodiscard]] int getNativeSocket() const noexcept;
    [[nodiscard]] const std::string& getHost() const noexcept;
    [[nodiscard]] std::uint16_t getPort() const noexcept;
    [[nodiscard]] bool isListening() const noexcept;

private:
    bool ensureListening();
    bool bindAndListen();
    void acceptConnection();
    void pollAndRead(Timeout timeout);

    std::string m_host;
    std::uint16_t m_port;
    std::size_t m_receiveBufferSize;
    Common::Io::UniqueFd m_serverFd;
    Common::Io::UniqueFd m_clientFd;
    TcpMetadata m_clientMetadata { };
    std::unique_ptr<Framing::IFramingParser> m_parser;
    std::vector<std::byte> m_readBuffer;
    bool m_listening { false };
    std::chrono::steady_clock::time_point m_lastBindAttempt { };
    ::Backend::StagedPoolWindow<32> m_poolWindow;
};

} // namespace Core::Net
