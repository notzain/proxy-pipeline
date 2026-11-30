#include "InProcRing.hpp"
#include <iterator>

namespace Proxy::Backend::InProc {

namespace {

    class ByteSpanCopyIterator {
    public:
        using iterator_category = std::input_iterator_tag;
        using value_type = std::vector<std::byte>;
        using difference_type = std::ptrdiff_t;
        using pointer = void;
        using reference = std::vector<std::byte>;

        explicit ByteSpanCopyIterator(const Common::Compat::span<const std::byte>* ptr) noexcept
            : m_ptr(ptr)
        {
        }

        std::vector<std::byte> operator*() const
        {
            return std::vector<std::byte>(m_ptr->begin(), m_ptr->end());
        }

        ByteSpanCopyIterator& operator++() noexcept
        {
            ++m_ptr;
            return *this;
        }

        ByteSpanCopyIterator operator++(int) noexcept
        {
            ByteSpanCopyIterator copy = *this;
            ++m_ptr;
            return copy;
        }

    private:
        const Common::Compat::span<const std::byte>* m_ptr;
    };

} // namespace

InProcRing::InProcRing()
    : m_queue(DefaultCapacity)
    , m_consumerToken(m_queue)
{
}

InProcRing::~InProcRing()
{
    stop();
}

bool InProcRing::push(Common::Compat::span<const std::byte> message)
{
    if (m_stopped.load(std::memory_order_acquire)) {
        return false;
    }
    return m_queue.enqueue(std::vector<std::byte>(message.begin(), message.end()));
}

std::size_t InProcRing::pushBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages)
{
    if (messages.empty() || m_stopped.load(std::memory_order_acquire)) {
        return 0;
    }
    const bool ok = m_queue.enqueue_bulk(ByteSpanCopyIterator(messages.data()), messages.size());
    return ok ? messages.size() : 0;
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
