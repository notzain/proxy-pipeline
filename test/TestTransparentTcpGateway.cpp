#include "TcpEgressHandler.hpp"
#include "TcpIngressHandler.hpp"
#include "backend/IBackend.hpp"
#include "backend/channel/IInputChannel.hpp"
#include "backend/channel/IOutputChannel.hpp"
#include "backend/message/MessageView.hpp"
#include "core/config/Configuration.hpp"
#include "core/handler/HandlerRunner.hpp"
#include "core/net/TcpInputChannel.hpp"
#include "core/net/TcpOutputChannel.hpp"
#include "core/net/framing/LengthFramingEncoder.hpp"
#include "core/net/framing/LengthFramingParser.hpp"
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace {

class DirectQueueChannel : public ::Backend::IInputChannel, public ::Backend::IOutputChannel {
public:
    explicit DirectQueueChannel(std::string name)
        : ::Backend::IInputChannel(name)
        , ::Backend::IOutputChannel(std::move(name))
    {
    }

    using ::Backend::IOutputChannel::send;
    using ::Backend::IOutputChannel::sendBatch;

    bool send(Common::Compat::span<const std::byte> message) override
    {
        std::lock_guard lock(m_mutex);
        m_queue.emplace_back(message.begin(), message.end());
        return true;
    }

    std::size_t sendBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages) override
    {
        std::lock_guard lock(m_mutex);
        for (const auto& msg : messages) {
            m_queue.emplace_back(msg.begin(), msg.end());
        }
        return messages.size();
    }

    Common::Net::BytesResult receiveSlot(::Backend::BufferSlot& slot, Timeout timeout) override
    {
        auto start = std::chrono::steady_clock::now();
        while (true) {
            {
                std::lock_guard lock(m_mutex);
                if (!m_queue.empty()) {
                    auto item = std::move(m_queue.front());
                    m_queue.erase(m_queue.begin());
                    std::size_t count = std::min(slot.buffer.size(), item.size());
                    std::memcpy(slot.buffer.data(), item.data(), count);
                    slot.size = count;
                    return Common::Net::BytesResult::ok(count);
                }
            }
            if (std::chrono::steady_clock::now() - start >= timeout) {
                break;
            }
            std::this_thread::sleep_for(5ms);
        }
        return Common::Net::BytesResult::err(Common::Net::ReceiveTimeout { });
    }

    Common::Net::BatchResult receiveBatch(Common::Compat::span<::Backend::BufferSlot> slots, Timeout timeout) override
    {
        std::size_t count = 0;
        for (auto& slot : slots) {
            auto res = receiveSlot(slot, count == 0 ? timeout : Timeout::zero());
            if (res.isErr()) {
                break;
            }
            ++count;
        }
        return count > 0 ? Common::Net::BatchResult::ok(count)
                         : Common::Net::BatchResult::err(Common::Net::ReceiveBatchFailure { .receivedCount = 0, .cause = Common::Net::ReceiveTimeout { } });
    }

private:
    std::mutex m_mutex;
    std::vector<std::vector<std::byte>> m_queue;
};

class QueueInputProxy : public ::Backend::IInputChannel {
public:
    explicit QueueInputProxy(std::shared_ptr<DirectQueueChannel> bus)
        : ::Backend::IInputChannel("internal_bus")
        , m_bus(std::move(bus))
    {
    }

    Common::Net::BytesResult receiveSlot(::Backend::BufferSlot& slot, Timeout timeout) override
    {
        return m_bus->receiveSlot(slot, timeout);
    }

    Common::Net::BatchResult receiveBatch(Common::Compat::span<::Backend::BufferSlot> slots, Timeout timeout) override
    {
        return m_bus->receiveBatch(slots, timeout);
    }

private:
    std::shared_ptr<DirectQueueChannel> m_bus;
};

class QueueOutputProxy : public ::Backend::IOutputChannel {
public:
    explicit QueueOutputProxy(std::shared_ptr<DirectQueueChannel> bus)
        : ::Backend::IOutputChannel("internal_bus")
        , m_bus(std::move(bus))
    {
    }

    using ::Backend::IOutputChannel::send;
    using ::Backend::IOutputChannel::sendBatch;

    bool send(Common::Compat::span<const std::byte> message) override
    {
        return m_bus->send(message);
    }

    std::size_t sendBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages) override
    {
        return m_bus->sendBatch(messages);
    }

private:
    std::shared_ptr<DirectQueueChannel> m_bus;
};

class DummyE2ETestBackend : public ::Backend::IBackend {
public:
    explicit DummyE2ETestBackend(std::shared_ptr<DirectQueueChannel> internalBus)
        : m_internalBus(std::move(internalBus))
    {
    }

    void configure(const ::Backend::IConfig&) override { }

    std::unique_ptr<::Backend::IInputChannel> createInputChannel(std::string_view, const ::Backend::IConfig&) override
    {
        return std::make_unique<QueueInputProxy>(m_internalBus);
    }

    std::unique_ptr<::Backend::IOutputChannel> createOutputChannel(std::string_view, const ::Backend::IConfig&) override
    {
        return std::make_unique<QueueOutputProxy>(m_internalBus);
    }

    std::shared_ptr<DirectQueueChannel> m_internalBus;
};

} // namespace

TEST_CASE("Transparent TCP Gateway: End-to-End Client -> Ingress -> Pipeline -> Egress -> Listener", "[gateway][transparent][e2e]")
{
    const std::uint16_t ingressPort = 19890;
    const std::uint16_t egressDestPort = 19891;

    // 1. Start External Listener (simulating the downstream service receiving packets)
    auto listenerParser = std::make_unique<Core::Net::Framing::LengthFramingParser>(Core::Net::Framing::LengthFramingConfig {
        .lengthBytes = 4,
        .endianness = Core::Net::Framing::Endianness::Big,
        .lengthIncludesPrefix = false });

    Core::Net::TcpInputChannel downstreamListener("downstream_listener", "127.0.0.1", egressDestPort, std::move(listenerParser));
    REQUIRE(downstreamListener.isListening());

    // 2. Shared direct queue channel representing internal IPC bus
    auto internalBus = std::make_shared<DirectQueueChannel>("internal_bus");
    DummyE2ETestBackend ingressBackend(internalBus);
    DummyE2ETestBackend egressBackend(internalBus);

    // 3. Configure and setup TcpIngressHandler
    Proxy::Handler::TcpIngressHandler ingressHandler(ingressBackend);
    ingressBackend.channels().registerOutputChannel(std::make_unique<DirectQueueChannel>("internal_bus_out"));
    ingressHandler.setOutputChannel(internalBus.get());

    Core::Config::Configuration ingressConfig;
    ingressConfig.set("ingress.host", std::string("127.0.0.1"));
    ingressConfig.set("ingress.port", std::to_string(ingressPort));
    ingressConfig.set("ingress.framing", std::string("length_prefixed"));
    ingressConfig.set("ingress.length_bytes", std::string("4"));
    ingressConfig.set("output_channels", std::vector<std::string> { "internal_bus" });

    Core::Handler::HandlerRunner ingressRunner(ingressHandler);
    REQUIRE(ingressRunner.configure(ingressConfig));

    // 4. Configure and setup TcpEgressHandler
    Proxy::Handler::TcpEgressHandler egressHandler(egressBackend);
    egressHandler.setInputChannel(internalBus.get());

    Core::Config::Configuration egressConfig;
    egressConfig.set("egress.dest_host", std::string("127.0.0.1"));
    egressConfig.set("egress.dest_port", std::to_string(egressDestPort));
    egressConfig.set("egress.framing", std::string("length_prefixed"));
    egressConfig.set("egress.length_bytes", std::string("4"));
    egressConfig.set("input_channels", std::vector<std::string> { "internal_bus" });

    Core::Handler::HandlerRunner egressRunner(egressHandler);
    REQUIRE(egressRunner.configure(egressConfig));

    // Start ingress and egress runners (registerSignals = false to allow multiple runners in single test process)
    ingressRunner.startAsync(false);
    egressRunner.startAsync(false);
    std::this_thread::sleep_for(100ms);

    // 5. External Client connects to Ingress and transmits a framed message
    auto clientEncoder = std::make_unique<Core::Net::Framing::LengthFramingEncoder>(Core::Net::Framing::LengthFramingConfig {
        .lengthBytes = 4,
        .endianness = Core::Net::Framing::Endianness::Big,
        .lengthIncludesPrefix = false });

    Core::Net::TcpOutputChannel externalClient("client", "127.0.0.1", ingressPort, std::move(clientEncoder));

    std::string originalPayload = "{\"action\":\"PLACE_ORDER\",\"symbol\":\"AAPL\",\"qty\":1000,\"price\":235.50}";
    auto originalPayloadBytes = Common::Compat::span<const std::byte>(
        reinterpret_cast<const std::byte*>(originalPayload.data()), originalPayload.size());

    bool clientSent = externalClient.send(originalPayloadBytes);
    REQUIRE(clientSent);

    // 6. Receive on Downstream Listener
    std::vector<std::byte> listenerRxBuf(2048);
    Backend::BufferSlot listenerSlot;
    listenerSlot.buffer = Common::Compat::span<std::byte>(listenerRxBuf.data(), listenerRxBuf.size());

    auto rxRes = downstreamListener.receiveSlot(listenerSlot, 1500ms);
    REQUIRE(rxRes.isOk());

    // 7. Verify transparency & indistinguishability:
    // Downstream listener extracts exactly the original payload without any Proxy internal headers leaking!
    auto listenerMsgView = Backend::MessageView::from(Common::Compat::span<const std::byte>(listenerSlot.buffer.data(), listenerSlot.size));
    REQUIRE(listenerMsgView.has_value());

    std::string receivedByListener(
        reinterpret_cast<const char*>(listenerMsgView->payload().data()),
        listenerMsgView->payload().size());

    REQUIRE(receivedByListener == originalPayload);

    ingressRunner.stop();
    egressRunner.stop();
}
