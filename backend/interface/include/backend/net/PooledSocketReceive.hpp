#pragma once

#include "backend/memory/StagedPoolWindow.hpp"
#include "backend/message/IngressFrame.hpp"
#include "common/compat/Span.hpp"
#include "common/net/ISocketPoller.hpp"
#include "common/net/ReceiveResult.hpp"
#include <chrono>

namespace Backend {

/**
 * @brief Drains up to `frames.size()` datagrams from @p socketFd via @p poller directly into
 *        blocks staged in @p poolWindow and populates @p frames with zero-copy `IngressFrame`s.
 *
 * Shared by datagram socket channels (`SocketInputChannel`, `UdsInputChannel`).
 */
[[nodiscard]] Common::Net::BatchResult receivePooledSocketBatch(
    int socketFd,
    Common::Net::ISocketPoller* poller,
    StagedPoolWindow<64>& poolWindow,
    Common::Compat::span<IngressFrame> frames,
    std::chrono::milliseconds timeout);

} // namespace Backend
