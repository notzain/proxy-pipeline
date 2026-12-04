#include "DummySendHandler.hpp"
#include "backend/IBackend.hpp"
#include "backend/message/EnvelopeEncoder.hpp"
#include "backend/message/MessageView.hpp"
#include "common/memory/ByteView.hpp"
#include "core/config/Configuration.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <utility>

namespace Proxy::Handler {

bool DummySendHandler::onConfigure(const Core::Config::Configuration& config)
{
    const std::int64_t sizeBytes = config.getOr<std::int64_t>("dummy.size_bytes", 0);
    if (sizeBytes < 0) {
        PROXY_LOG_ERROR("DummySendHandler: dummy.size_bytes must be >= 0");
        return false;
    }

    if (sizeBytes > 0) {
        const auto targetSize = static_cast<std::size_t>(sizeBytes);
        const std::string seed = config.getOr<std::string>("dummy.message", "ProxyBenchPayload-");
        const std::string_view pattern = seed.empty() ? std::string_view("X") : std::string_view(seed);
        m_messageText.resize(targetSize);
        for (std::size_t i = 0; i < targetSize; ++i) {
            m_messageText[i] = pattern[i % pattern.size()];
        }
    } else {
        m_messageText = config.getOr<std::string>("dummy.message", "Hello from DummySend!");
    }

    const int delayMs = std::max(0, config.getOr<int>("dummy.delay_ms", 1000));
    m_delay = std::chrono::milliseconds(delayMs);

    const std::int64_t count = config.getOr<std::int64_t>("dummy.count", 0);
    m_maxCount = count > 0 ? static_cast<std::uint64_t>(count) : 0;
    m_sentCount = 0;

    const std::int64_t batchSize = config.getOr<std::int64_t>("dummy.batch_size", 1);
    if (batchSize < 1) {
        PROXY_LOG_ERROR("DummySendHandler: dummy.batch_size must be >= 1");
        return false;
    }
    m_batchSize = static_cast<std::size_t>(batchSize);
    m_packedEnvelope.clear();
    m_batchSpans.clear();
    if (m_batchSize > 1) {
        auto packed = Backend::EnvelopeEncoder::packRaw(Common::Memory::ByteView(m_messageText));
        if (!packed) {
            PROXY_LOG_ERROR("DummySendHandler: failed to pack envelope for batch emission");
            return false;
        }
        m_packedEnvelope = std::move(*packed);
        m_batchSpans.assign(
            m_batchSize,
            Common::Compat::span<const std::byte>(m_packedEnvelope.data(), m_packedEnvelope.size()));
    }

    return true;
}

Core::Handler::StepAction DummySendHandler::step()
{
    if (m_maxCount > 0 && m_sentCount >= m_maxCount) {
        return Core::Handler::RepeatNever { };
    }

    auto& outChan = outputChannel();
    if (m_batchSize > 1) {
        const std::size_t toSend = (m_maxCount > 0)
            ? std::min<std::size_t>(m_batchSize, static_cast<std::size_t>(m_maxCount - m_sentCount))
            : m_batchSize;
        const std::size_t sent = outChan.sendBatch(
            Common::Compat::span<const Common::Compat::span<const std::byte>>(m_batchSpans.data(), toSend));
        if (sent == 0) {
            return Core::Handler::RepeatAfter(std::chrono::milliseconds(10));
        }
        m_sentCount += sent;
    } else {
        if (!outChan.send(Backend::MessageView(Common::Memory::ByteView(m_messageText)))) {
            return Core::Handler::RepeatAfter(std::chrono::milliseconds(10));
        }
        ++m_sentCount;
    }

    if (m_maxCount > 0 && m_sentCount >= m_maxCount) {
        return Core::Handler::RepeatNever { };
    }
    if (m_delay.count() <= 0) {
        return Core::Handler::RepeatNow { };
    }
    return Core::Handler::RepeatEvery(m_delay);
}

} // namespace Proxy::Handler
