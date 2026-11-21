#include "backend/vendor/VendorInputChannel.hpp"
#include "backend/memory/Lease.hpp"
#include "backend/vendor/VendorBackend.hpp"
#include "backend/vendor/VendorRelayNode.hpp"
#include "common/diagnostics/RateLimitedLogging.hpp"
#include "log/Log.hpp"
#include <utility>

namespace Backend::Vendor {

VendorInputChannel::VendorInputChannel(
    std::string name,
    std::shared_ptr<Sdk::VendorManager> manager,
    std::shared_ptr<Sdk::VendorReceiver> receiver,
    std::size_t capacity)
    : ::Backend::IInputChannel(std::move(name))
    , m_manager(std::move(manager))
    , m_receiver(std::move(receiver))
    , m_relayPool(capacity)
{
}

VendorInputChannel::VendorInputChannel(
    std::string name,
    VendorBackend& backend,
    std::shared_ptr<Sdk::VendorReceiver> receiver,
    std::size_t capacity)
    : VendorInputChannel(std::move(name), backend.vendorManager(), std::move(receiver), capacity)
{
}

VendorInputChannel::~VendorInputChannel() = default;

void VendorInputChannel::setReceiver(std::shared_ptr<Sdk::VendorReceiver> receiver)
{
    m_receiver = std::move(receiver);
}

std::size_t VendorInputChannel::capacity() const noexcept
{
    return m_relayPool.capacity();
}

Common::Net::BatchResult VendorInputChannel::receiveBatch(
    Common::Compat::span<::Backend::IngressFrame> frames,
    Timeout timeout)
{
    if (frames.empty()) {
        return Common::Net::BatchResult::err({ 0, Common::Net::ReceiveFailure { std::make_error_code(std::errc::invalid_argument) } });
    }
    if (!m_receiver) {
        return Common::Net::BatchResult::err({ 0, Common::Net::ReceiveClosed { } });
    }
    if (!m_manager) {
        PROXY_LOG_ERROR("VendorManager not initialized");
        return Common::Net::BatchResult::err({ 0, Common::Net::ReceiveFailure { } });
    }

    std::size_t count = 0;
    for (auto& frame : frames) {
        frame.reset();
        const int waitMs = (count == 0) ? static_cast<int>(timeout.count()) : 0;

        // Backpressure invariant: acquire node lease BEFORE reading from receiver.
        auto node = m_relayPool.acquire();
        if (!node) {
            const auto exhaustedCount = m_poolExhaustionCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if (Common::Diagnostics::shouldLogEventCount(exhaustedCount)) {
                PROXY_LOG_WARN("Relay pool capacity reached on channel '{channel}'; applying ingress backpressure",
                    name(), exhaustedCount);
            }
            break;
        }
        node->pool = &m_relayPool;

        if (!m_receiver->receive(&node->message, waitMs)) {
            break;
        }

        node->manager = m_manager;
        node->consumed = false;

        if (!node->preparePayload()) {
            m_manager->drop(node->message);
            return Common::Net::BatchResult::err({ count, Common::Net::ReceiveFailure { } });
        }

        const auto view = node->payloadView();
        ::Backend::Lease lease(
            node.release(),
            &VendorRelayNode::settle,
            &VendorRelayNode::recycle);

        frame.assign(view, std::move(lease), ::Backend::PayloadFormat::Raw);
        ++count;
    }

    if (count == 0) {
        return Common::Net::BatchResult::err({ 0, Common::Net::ReceiveTimeout { } });
    }
    return Common::Net::BatchResult::ok(count);
}

} // namespace Backend::Vendor
