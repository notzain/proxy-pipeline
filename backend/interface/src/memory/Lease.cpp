#include "backend/memory/Lease.hpp"
#include <utility>

namespace Backend {

Lease::Lease(void* context, const Ops* ops) noexcept
    : m_context(context)
    , m_ops(ops)
    , m_armed(ops != nullptr && ops->settler != nullptr)
{
}

Lease::~Lease() noexcept
{
    if (m_armed && m_ops != nullptr && m_ops->settler != nullptr) {
        m_ops->settler(m_context, Settlement::Release);
    }
    if (m_ops != nullptr && m_ops->deleter != nullptr) {
        m_ops->deleter(m_context);
    }
}

Lease::Lease(Lease&& other) noexcept
    : m_context(std::exchange(other.m_context, nullptr))
    , m_ops(std::exchange(other.m_ops, nullptr))
    , m_armed(std::exchange(other.m_armed, false))
{
}

Lease& Lease::operator=(Lease&& other) noexcept
{
    if (this != &other) {
        if (m_armed && m_ops != nullptr && m_ops->settler != nullptr) {
            m_ops->settler(m_context, Settlement::Release);
        }
        if (m_ops != nullptr && m_ops->deleter != nullptr) {
            m_ops->deleter(m_context);
        }

        m_context = std::exchange(other.m_context, nullptr);
        m_ops = std::exchange(other.m_ops, nullptr);
        m_armed = std::exchange(other.m_armed, false);
    }
    return *this;
}

void Lease::settle(Settlement outcome) noexcept
{
    if (m_armed && m_ops != nullptr && m_ops->settler != nullptr) {
        m_armed = false;
        m_ops->settler(m_context, outcome);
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
    m_armed = false;
}

bool Lease::active() const noexcept
{
    return m_armed && m_ops != nullptr && m_ops->settler != nullptr;
}

Lease::operator bool() const noexcept
{
    return active();
}

std::string_view Lease::describeBacking() const noexcept
{
    if (m_context != nullptr && m_ops != nullptr && m_ops->describe != nullptr) {
        return m_ops->describe(m_context);
    }
    return { };
}

} // namespace Backend
