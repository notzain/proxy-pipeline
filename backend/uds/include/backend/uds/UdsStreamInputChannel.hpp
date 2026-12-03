#pragma once

#include "backend/channel/IInputChannel.hpp"
#include "backend/uds/UdsStreamHeader.hpp"
#include "common/memory/BufferPool.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Proxy::Backend::Uds {

using Common::Net::BatchResult;
using Common::Net::BytesResult;

/**
 * @brief Input channel receiving `UdsStreamHeader`-framed messages over a `SOCK_STREAM` UDS socket.
 *
 * Frames `<= BufferPool::blockSize()` are read directly into pooled blocks; larger frames fall
 * back to a lease-owned heap buffer. Automatically accepts reconnecting senders on peer EOF.
 */
class UdsStreamInputChannel : public ::Backend::IInputChannel {
public:
    UdsStreamInputChannel(
        std::string name,
        std::string socketPath,
        std::shared_ptr<Common::Memory::BufferPool> pool = nullptr);
    ~UdsStreamInputChannel() override;

    BatchResult receiveBatch(
        Common::Compat::span<::Backend::IngressFrame> frames,
        Timeout timeout) override;

private:
    enum class ReadStatus { Complete,
        WouldBlock,
        Closed };

    std::string m_socketPath;
    int m_listenFd { -1 };
    int m_clientFd { -1 };
    std::shared_ptr<Common::Memory::BufferPool> m_pool;

    std::array<std::byte, UdsStreamHeader::WireSize> m_headerBuf { };
    std::size_t m_headerBytesRead { 0 };
    std::uint32_t m_expectedPayloadLen { 0 };
    std::size_t m_payloadBytesRead { 0 };
    std::optional<Common::Memory::BufferPool::ClaimedBlock> m_activePoolBlock;
    std::unique_ptr<std::vector<std::byte>> m_activeHeapBuf;

    void closeSockets() noexcept;
    void closeClient() noexcept;
    void resetPartialFrame() noexcept;
    void openAndBindSocket();
    bool tryAcceptClient() noexcept;

    [[nodiscard]] ReadStatus readInto(std::byte* dst, std::size_t& bytesRead, std::size_t targetBytes) noexcept;
    void allocatePayloadBuffer();
    void finalizeFrame(::Backend::IngressFrame& outFrame) noexcept;
};

} // namespace Proxy::Backend::Uds
