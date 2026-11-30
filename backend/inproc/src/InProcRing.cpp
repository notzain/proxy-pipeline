#include "InProcRing.hpp"
#include <cstring>
#include <iterator>
#include <utility>
#include <vector>

namespace Proxy::Backend::InProc {

namespace {

    ::Backend::IngressFrame buildFrame(
        const std::shared_ptr<Common::Memory::BufferPool>& pool,
        Common::Compat::span<const std::byte> message)
    {
        ::Backend::IngressFrame frame;
        if (pool && message.size() <= pool->blockSize()) {
            if (auto block = pool->acquireBlock()) {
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

        const auto format = (pool && message.size() > pool->blockSize())
            ? ::Backend::PayloadFormat::Raw
            : ::Backend::PayloadFormat::Enveloped;
        std::vector<std::byte> owned(message.begin(), message.end());
        (void)frame.assignOwned(std::move(owned), format);
        return frame;
    }

    class FrameBuildIterator {
    public:
        using iterator_category = std::input_iterator_tag;
        using value_type = ::Backend::IngressFrame;
        using difference_type = std::ptrdiff_t;
        using pointer = void;
        using reference = ::Backend::IngressFrame;

        FrameBuildIterator(
            const std::shared_ptr<Common::Memory::BufferPool>* pool,
            const Common::Compat::span<const std::byte>* ptr) noexcept
            : m_pool(pool)
            , m_ptr(ptr)
        {
        }

        ::Backend::IngressFrame operator*() const
        {
            return buildFrame(*m_pool, *m_ptr);
        }

        FrameBuildIterator& operator++() noexcept
        {
            ++m_ptr;
            return *this;
        }

        FrameBuildIterator operator++(int) noexcept
        {
            FrameBuildIterator copy = *this;
            ++m_ptr;
            return copy;
        }

    private:
        const std::shared_ptr<Common::Memory::BufferPool>* m_pool;
        const Common::Compat::span<const std::byte>* m_ptr;
    };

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
    const bool ok = m_queue.enqueue_bulk(FrameBuildIterator(&m_pool, messages.data()), messages.size());
    return ok ? messages.size() : 0;
}

std::size_t InProcRing::drain(Common::Compat::span<::Backend::IngressFrame> outFrames)
{
    if (outFrames.empty()) {
        return 0;
    }
    return m_queue.try_dequeue_bulk(m_consumerToken, outFrames.data(), outFrames.size());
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
