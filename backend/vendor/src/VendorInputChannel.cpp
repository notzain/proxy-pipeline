#include "backend/vendor/VendorInputChannel.hpp"
#include "backend/memory/Lease.hpp"
#include "backend/vendor/VendorBackend.hpp"
#include "backend/vendor/VendorRelayNode.hpp"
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
    , m_relayPool(std::make_shared<Common::Memory::ObjectPool<VendorRelayNode>>(capacity, false))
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
    return m_relayPool->capacity();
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
        auto node = m_relayPool->acquire();
        if (!node) {
            PROXY_LOG_WARN_EVERY(std::chrono::seconds(5), "Relay pool capacity reached on channel '{channel}'; applying ingress backpressure",
                name());
            break;
        }

        if (!m_receiver->receive(&node->message, waitMs)) {
            break;
        }

        node->manager = m_manager;
        node->consumed.store(false, std::memory_order_relaxed);

        if (!node->preparePayload()) {
            m_manager->drop(node->message);
            return Common::Net::BatchResult::err({ count, Common::Net::ReceiveFailure { } });
        }

        node->pool = m_relayPool;
        const auto view = node->payloadView();
        auto lease = ::Backend::Lease::make<
            VendorRelayNode,
            &VendorRelayNode::settle,
            &VendorRelayNode::recycle,
            &VendorRelayNode::describe>(
            node.release());

        frame.assign(view, std::move(lease), ::Backend::PayloadFormat::Raw);
        ++count;
    }

    if (count == 0) {
        return Common::Net::BatchResult::err({ 0, Common::Net::ReceiveTimeout { } });
    }
    return Common::Net::BatchResult::ok(count);
}

} // namespace Backend::Vendor
