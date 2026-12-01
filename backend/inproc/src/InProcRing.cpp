#include "InProcRing.hpp"
#include <array>
#include <cstring>
#include <iterator>
#include <utility>
#include <vector>

namespace Proxy::Backend::InProc {

namespace {

    ::Backend::IngressFrame buildOwnedFrame(
        const std::shared_ptr<Common::Memory::BufferPool>& pool,
        Common::Compat::span<const std::byte> message)
    {
        ::Backend::IngressFrame frame;
        const auto format = (pool && message.size() > pool->blockSize())
            ? ::Backend::PayloadFormat::Raw
            : ::Backend::PayloadFormat::Enveloped;
        std::vector<std::byte> owned(message.begin(), message.end());
        (void)frame.assignOwned(std::move(owned), format);
        return frame;
    }

    ::Backend::IngressFrame buildFrame(
        const std::shared_ptr<Common::Memory::BufferPool>& pool,
        Common::Compat::span<const std::byte> message)
    {
        if (pool && message.size() <= pool->blockSize()) {
            if (auto block = pool->acquireBlock()) {
                ::Backend::IngressFrame frame;
                if (!message.empty()) {
                    std::memcpy(block->writable.data(), message.data(), message.size());
                }
                frame.assign(
                    Common::Compat::span<const std::byte>(block->writable.data(), message.size()),
                    *pool,
                    block->blockIndex,
                    ::Backend::PayloadFormat::Enveloped);
                return frame;
            }
        }
        return buildOwnedFrame(pool, message);
    }

} // namespace

InProcRing::InProcRing(std::shared_ptr<Common::Memory::BufferPool> pool)
    : m_pool(std::move(pool))
    , m_queue(DefaultCapacity)
    , m_consumerToken(m_queue)
{
}

InProcRing::~InProcRing()
{
    stop();
}

::Backend::IngressFrame InProcRing::makeFrame(Common::Compat::span<const std::byte> message) const
{
    return buildFrame(m_pool, message);
}

bool InProcRing::push(Common::Compat::span<const std::byte> message)
{
    if (m_stopped.load(std::memory_order_acquire)) {
        return false;
    }
    return m_queue.enqueue(makeFrame(message));
}

std::size_t InProcRing::pushBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages)
{
    if (messages.empty() || m_stopped.load(std::memory_order_acquire)) {
        return 0;
    }

    constexpr std::size_t ChunkSize = 64;
    std::array<Common::Memory::BufferPool::ClaimedBlock, ChunkSize> claimed { };
    std::array<::Backend::IngressFrame, ChunkSize> frames;

    std::size_t pushed = 0;
    while (pushed < messages.size()) {
        const std::size_t remaining = messages.size() - pushed;
        const std::size_t chunk = remaining < ChunkSize ? remaining : ChunkSize;

        // Acquire all needed BufferPool blocks for this chunk in a single atomic CAS.
        std::size_t poolNeeded = 0;
        if (m_pool) {
            const std::size_t maxBlock = m_pool->blockSize();
            for (std::size_t i = 0; i < chunk; ++i) {
                if (messages[pushed + i].size() <= maxBlock) {
                    ++poolNeeded;
                }
            }
        }

        const std::size_t poolAcquired = (poolNeeded > 0)
            ? m_pool->acquireBlocks(Common::Compat::span<Common::Memory::BufferPool::ClaimedBlock>(claimed.data(), poolNeeded))
            : 0;
        std::size_t poolCursor = 0;

        for (std::size_t i = 0; i < chunk; ++i) {
            const auto msg = messages[pushed + i];
            if (m_pool && msg.size() <= m_pool->blockSize() && poolCursor < poolAcquired) {
                const auto& blk = claimed[poolCursor++];
                if (!msg.empty()) {
                    std::memcpy(blk.writable.data(), msg.data(), msg.size());
                }
                frames[i].assign(
                    Common::Compat::span<const std::byte>(blk.writable.data(), msg.size()),
                    *m_pool,
                    blk.blockIndex,
                    ::Backend::PayloadFormat::Enveloped);
            } else {
                frames[i] = buildOwnedFrame(m_pool, msg);
            }
        }

        if (!m_queue.enqueue_bulk(std::make_move_iterator(frames.data()), chunk)) {
            break;
        }
        pushed += chunk;
    }

    return pushed;
}

std::size_t InProcRing::drain(
    Common::Compat::span<::Backend::IngressFrame> outFrames,
    std::chrono::milliseconds timeout)
{
    if (outFrames.empty()) {
        return 0;
    }
    const std::size_t immediate = m_queue.try_dequeue_bulk(m_consumerToken, outFrames.data(), outFrames.size());
    if (immediate > 0 || timeout.count() <= 0 || m_stopped.load(std::memory_order_acquire)) {
        return immediate;
    }
    return m_queue.wait_dequeue_bulk_timed(m_consumerToken, outFrames.data(), outFrames.size(), timeout);
}

void InProcRing::stop() noexcept
{
    m_stopped.store(true, std::memory_order_release);
}

std::size_t InProcRing::size() const noexcept
{
    return m_queue.size_approx();
}

bool InProcRing::empty() const noexcept
{
    return m_queue.size_approx() == 0;
}

} // namespace Proxy::Backend::InProc
