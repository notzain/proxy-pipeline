#include "DummySendHandler.hpp"
#include "backend/IBackend.hpp"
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

    return true;
}

Core::Handler::StepAction DummySendHandler::step()
{
    if (m_maxCount > 0 && m_sentCount >= m_maxCount) {
        return Core::Handler::RepeatNever { };
    }

    auto& outChan = outputChannel();
    if (!outChan.send(Backend::MessageView(Common::Memory::ByteView(m_messageText)))) {
        return Core::Handler::RepeatAfter(std::chrono::milliseconds(10));
    }
    ++m_sentCount;

    if (m_maxCount > 0 && m_sentCount >= m_maxCount) {
        return Core::Handler::RepeatNever { };
    }
    if (m_delay.count() <= 0) {
        return Core::Handler::RepeatNow { };
    }
    return Core::Handler::RepeatEvery(m_delay);
}

} // namespace Proxy::Handler
