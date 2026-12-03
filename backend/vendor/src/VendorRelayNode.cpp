#include "backend/vendor/VendorRelayNode.hpp"
#include "log/Log.hpp"
#include <filesystem>
#include <system_error>

namespace Backend::Vendor {

Common::Compat::span<const std::byte> VendorRelayNode::payloadView() const noexcept
{
    if (mapping && mapping->size() > 0) {
        return mapping->span();
    }
    const auto bytePayload = message.getBytePayload();
    if (bytePayload.data != nullptr) {
        return Common::Compat::span<const std::byte>(bytePayload.data, bytePayload.length);
    }
    return { };
}

bool VendorRelayNode::preparePayload() noexcept
{
    const std::string& filePath = message.getPayloadFilePath();
    if (filePath.empty()) {
        return true;
    }

    std::error_code ec;
    const auto fileSize = static_cast<std::size_t>(std::filesystem::file_size(filePath, ec));
    if (ec) {
        PROXY_LOG_ERROR_EVERY(std::chrono::seconds(5), "Failed to read payload file '{filePath}'",
            filePath, message.getId());
        return false;
    }

    if (fileSize > 0) {
        mapping = Common::Io::MappedFile::open(filePath);
        if (!mapping) {
            PROXY_LOG_ERROR_EVERY(std::chrono::seconds(5), "Failed to map payload file '{filePath}'",
                filePath, message.getId());
            return false;
        }
    }
    return true;
}

void VendorRelayNode::reset() noexcept
{
    message = Sdk::VendorMessage { };
    mapping.reset();
    manager.reset();
    pool.reset();
    consumed.store(false, std::memory_order_release);
}

void VendorRelayNode::settle(void* ctx, ::Backend::Settlement outcome) noexcept
{
    auto* n = static_cast<VendorRelayNode*>(ctx);
    if (!n || n->consumed.load(std::memory_order_acquire) || !n->manager) {
        return;
    }
    const std::uint64_t msgId = n->message.getId();
    switch (outcome) {
    case ::Backend::Settlement::Ack:
        PROXY_LOG_DEBUG("Finalizing message", msgId);
        n->manager->finalize(n->message);
        break;
    case ::Backend::Settlement::Reject:
    case ::Backend::Settlement::Release:
        PROXY_LOG_DEBUG("Dropping message", msgId);
        n->manager->drop(n->message);
        break;
    }
}

void VendorRelayNode::recycle(void* ctx) noexcept
{
    auto* n = static_cast<VendorRelayNode*>(ctx);
    if (!n) {
        return;
    }

    auto poolRef = std::move(n->pool);
    n->reset();

    std::unique_ptr<VendorRelayNode> node(n);
    if (poolRef) {
        poolRef->release(std::move(node));
    }
}

std::string_view VendorRelayNode::describe(const void* /*ctx*/) noexcept
{
    return "vendor:relay";
}

} // namespace Backend::Vendor
