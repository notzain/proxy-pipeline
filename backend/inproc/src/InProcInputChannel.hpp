#pragma once

#include "InProcRing.hpp"
#include "backend/channel/IInputChannel.hpp"
#include "backend/memory/StagedPoolWindow.hpp"
#include "common/memory/BufferPool.hpp"
#include <memory>
#include <string>

namespace Proxy::Backend::InProc {

/**
 * @brief In-process message input channel reading from a lock-free SpscQueue ring.
 */
class InProcInputChannel : public ::Backend::IInputChannel {
public:
    InProcInputChannel(
        std::string name,
        std::shared_ptr<InProcRing> ring,
        std::shared_ptr<Common::Memory::BufferPool> pool = nullptr);
    ~InProcInputChannel() override;

    Common::Net::BytesResult receiveFrame(::Backend::IngressFrame& frame, Timeout timeout) override;

    Common::Net::BatchResult receiveBatch(
        Common::Compat::span<::Backend::IngressFrame> frames,
        Timeout timeout) override;

private:
    std::shared_ptr<InProcRing> m_ring;
    ::Backend::StagedPoolWindow<64> m_poolWindow;
};

} // namespace Proxy::Backend::InProc
