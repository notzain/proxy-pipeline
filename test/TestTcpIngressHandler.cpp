#include "TcpIngressHandler.hpp"
#include "backend/IBackend.hpp"
#include "backend/channel/IInputChannel.hpp"
#include "backend/channel/IOutputChannel.hpp"
#include "backend/message/MessageView.hpp"
#include "core/config/Configuration.hpp"
#include "core/handler/HandlerRunner.hpp"
#include "core/net/TcpMetadata.hpp"
#include "core/net/TcpOutputChannel.hpp"
#include "core/net/framing/LengthFramingEncoder.hpp"
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace {

class TestTcpOutputChannel : public ::Backend::IOutputChannel {
public:
    explicit TestTcpOutputChannel(std::string name)
        : ::Backend::IOutputChannel(std::move(name))
    {
    }

    using ::Backend::IOutputChannel::send;
    using ::Backend::IOutputChannel::sendBatch;

    bool send(Common::Compat::span<const std::byte> message) override
    {
        std::lock_guard lock(m_mutex);
        m_sentMessages.emplace_back(message.begin(), message.end());
        return true;
    }

    std::size_t sendBatch(Common::Compat::span<const Common::Compat::span<const std::byte>> messages) override
    {
        std::lock_guard lock(m_mutex);
        for (const auto& msg : messages) {
            m_sentMessages.emplace_back(msg.begin(), msg.end());
        }
        return messages.size();
    }

    std::vector<std::vector<std::byte>> getSentMessages() const
    {
        std::lock_guard lock(m_mutex);
        return m_sentMessages;
    }

private:
    mutable std::mutex m_mutex;
    std::vector<std::vector<std::byte>> m_sentMessages;
};

class DummyTcpTestBackend : public ::Backend::IBackend {
public:
    void configure(const ::Backend::IConfig&) override { }

    std::unique_ptr<::Backend::IInputChannel> createInputChannel(std::string_view, const ::Backend::IConfig&) override
    {
        return nullptr;
    }

    std::unique_ptr<::Backend::IOutputChannel> createOutputChannel(std::string_view name, const ::Backend::IConfig&) override
    {
        auto channel = std::make_unique<TestTcpOutputChannel>(std::string(name));
        m_lastCreatedOutput = channel.get();
        return channel;
    }

    TestTcpOutputChannel* m_lastCreatedOutput { nullptr };
};

} // namespace

TEST_CASE("TcpIngressHandler: Configuration, Ingress and Message Forwarding via HandlerRunner", "[handler][tcp_ingress]")
{
    const std::uint16_t ingressPort = 19888;

    Core::Config::Configuration config;
    config.set("ingress.host", std::string("127.0.0.1"));
    config.set("ingress.port", std::to_string(ingressPort));
    config.set("ingress.framing", std::string("length_prefixed"));
    config.set("ingress.length_bytes", std::string("4"));
    config.set("output_channels", std::vector<std::string> { "pipeline_ingress_queue" });

    DummyTcpTestBackend backend;
    Proxy::Handler::TcpIngressHandler handler(backend);
    Core::Handler::HandlerRunner runner(handler);

    REQUIRE(runner.configure(config));
    REQUIRE(backend.m_lastCreatedOutput != nullptr);
    REQUIRE(handler.role() == Core::Handler::HandlerRole::ExternalIngress);
    REQUIRE(handler.protocol() == Core::Handler::Protocols::Tcp);

    SECTION("Client connects, sends framed message, handler receives and forwards into pipeline")
    {
        runner.startAsync();
        std::this_thread::sleep_for(50ms);

        auto encoder = std::make_unique<Core::Net::Framing::LengthFramingEncoder>(Core::Net::Framing::LengthFramingConfig {
            .lengthBytes = 4,
            .endianness = Core::Net::Framing::Endianness::Big,
            .lengthIncludesPrefix = false });

        Core::Net::TcpOutputChannel clientOut("client_out", "127.0.0.1", ingressPort, std::move(encoder));
        std::string payload = "Hello TcpIngressHandler -> Pipeline Forwarding!";
        bool sendOk = clientOut.send(Common::Compat::span<const std::byte>(
            reinterpret_cast<const std::byte*>(payload.data()), payload.size()));
        REQUIRE(sendOk);

        std::this_thread::sleep_for(150ms);
        runner.stop();

        auto sentMessages = backend.m_lastCreatedOutput->getSentMessages();
        REQUIRE(sentMessages.size() == 1);

        auto forwardedView = Backend::MessageView::from(sentMessages[0]);
        REQUIRE(forwardedView.has_value());
        REQUIRE(forwardedView->protocol().value() == IPPROTO_TCP);

        auto tcpMeta = forwardedView->getMetadata<Core::Net::TcpMetadata>();
        REQUIRE(tcpMeta.has_value());
        REQUIRE(tcpMeta->dstPort == htons(ingressPort));

        std::string forwardedPayload(reinterpret_cast<const char*>(forwardedView->payload().data()), forwardedView->payload().size());
        REQUIRE(forwardedPayload == payload);
    }
}
