#include "backend/vendor/VendorOutputChannel.hpp"
#include "backend/message/MessageView.hpp"
#include "backend/vendor/VendorRelayNode.hpp"
#include "log/Log.hpp"
#include <utility>

namespace Backend::Vendor {

VendorOutputChannel::VendorOutputChannel(
    std::string name,
    std::shared_ptr<Sdk::VendorManager> manager,
    std::shared_ptr<Sdk::VendorSender> sender)
    : ::Backend::IOutputChannel(std::move(name))
    , m_manager(std::move(manager))
    , m_sender(std::move(sender))
{
}

void VendorOutputChannel::setSender(std::shared_ptr<Sdk::VendorSender> sender)
{
    m_sender = std::move(sender);
}

bool VendorOutputChannel::send(Common::Compat::span<const std::byte> message)
{
    if (!m_sender) {
        PROXY_LOG_WARN_EVERY(std::chrono::seconds(5), "send() called without initialized VendorSender on channel '{channel}'",
            name());
        return false;
    }

    auto payloadSpan = message;
    if (const auto view = ::Backend::MessageView::from(message)) {
        payloadSpan = view->payload();
    }

    std::string payloadStr(
        reinterpret_cast<const char*>(payloadSpan.data()),
        payloadSpan.size());

    Sdk::VendorMessage outMsg(0, std::move(payloadStr));
    return m_sender->send(outMsg);
}

bool VendorOutputChannel::send(const ::Backend::MessageView& message)
{
    if (!m_sender) {
        PROXY_LOG_WARN_EVERY(std::chrono::seconds(5), "send() called without initialized VendorSender on channel '{channel}'",
            name());
        return false;
    }

    // Inspect the underlying token using type-safe Lease::tryAs<VendorRelayNode>()
    if (auto token = message.token()) {
        if (auto node = token->tryAs<VendorRelayNode>()) {
            if (!node->consumed.load(std::memory_order_acquire) && node->manager == m_manager) {
                const auto nodeSpan = node->payloadView();
                const auto msgSpan = message.payload();
                const bool payloadUnmodified = (nodeSpan.data() == msgSpan.data() && nodeSpan.size() == msgSpan.size());
                if (payloadUnmodified) {
                    bool expected = false;
                    if (node->consumed.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
                        if (!m_sender->send(node->message)) {
                            node->consumed.store(false, std::memory_order_release);
                            return false;
                        }
                        token->disarm();
                        return true;
                    }
                }
            }
        }
    }

    // Fallback if payload was transformed via withPayload(), cross-manager, non-token, or already consumed by fan-out
    const auto payloadSpan = message.payload();
    std::string payloadStr(
        reinterpret_cast<const char*>(payloadSpan.data()),
        payloadSpan.size());

    Sdk::VendorMessage outMsg(0, std::move(payloadStr));
    return m_sender->send(outMsg);
}

std::size_t VendorOutputChannel::sendBatch(Common::Compat::span<const ::Backend::MessageView> messages)
{
    std::size_t count = 0;
    for (const auto& msg : messages) {
        if (send(msg)) {
            ++count;
        }
    }
    return count;
}

} // namespace Backend::Vendor
