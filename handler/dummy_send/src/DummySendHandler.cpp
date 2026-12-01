#include "DummySendHandler.hpp"
#include "backend/IBackend.hpp"
#include "backend/message/MessageView.hpp"
#include "common/memory/ByteView.hpp"
#include "core/config/Configuration.hpp"
#include "log/Log.hpp"
#include <utility>

namespace Proxy::Handler {

bool DummySendHandler::onConfigure(const Core::Config::Configuration& config)
{
    m_messageText = config.getOr<std::string>("dummy.message", "Hello from DummySend!");

    int delayMs = config.getOr<int>("dummy.delay_ms", 1000);
    m_delay = std::chrono::milliseconds(delayMs);
    m_lastSendTime = std::chrono::steady_clock::now() - m_delay;

    return true;
}

void DummySendHandler::step()
{
    auto now = std::chrono::steady_clock::now();
    if (now - m_lastSendTime >= m_delay) {
        m_lastSendTime = now;

        auto& outChan = outputChannel();
        // PROXY_LOG_INFO("Sending message to channel '{}': {}", outChan.name(), m_messageText);
        outChan.send(Backend::MessageView(Common::Memory::ByteView(m_messageText)));
    }
}

} // namespace Proxy::Handler
