#include "backend/memory/Lease.hpp"
#include <utility>

namespace Backend {

Lease::Lease(
    void* context,
    SettlerFn settler,
    DeleterFn deleter) noexcept
    : m_context(context)
    , m_settler(settler)
    , m_deleter(deleter)
{
}

Lease::~Lease() noexcept
{
    if (m_context) {
        if (m_settler) {
            m_settler(m_context, Settlement::Release);
            m_settler = nullptr;
        }
        if (m_deleter) {
            m_deleter(m_context);
            m_deleter = nullptr;
        }
        m_context = nullptr;
    }
}

Lease::Lease(Lease&& other) noexcept
    : m_context(std::exchange(other.m_context, nullptr))
    , m_settler(std::exchange(other.m_settler, nullptr))
    , m_deleter(std::exchange(other.m_deleter, nullptr))
{
}

Lease& Lease::operator=(Lease&& other) noexcept
{
    if (this != &other) {
        release();
        if (m_context && m_deleter) {
            m_deleter(m_context);
        }
        m_context = std::exchange(other.m_context, nullptr);
        m_settler = std::exchange(other.m_settler, nullptr);
        m_deleter = std::exchange(other.m_deleter, nullptr);
    }
    return *this;
}

void Lease::settle(Settlement outcome) noexcept
{
    if (m_context && m_settler) {
        auto* const ctx = m_context;
        auto const fn = m_settler;
        m_settler = nullptr;
        fn(ctx, outcome);
    }
}

void Lease::ack() noexcept
{
    settle(Settlement::Ack);
}

void Lease::reject() noexcept
{
    settle(Settlement::Reject);
}

void Lease::release() noexcept
{
    settle(Settlement::Release);
}

void Lease::disarm() noexcept
{
    m_settler = nullptr;
}

bool Lease::active() const noexcept
{
    return m_context != nullptr && m_settler != nullptr;
}

Lease::operator bool() const noexcept
{
    return active();
}

void* Lease::context() const noexcept
{
    return m_context;
}

Lease::SettlerFn Lease::settler() const noexcept
{
    return m_settler;
}

} // namespace Backend
