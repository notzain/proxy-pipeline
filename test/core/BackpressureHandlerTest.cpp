#include "backend/IBackend.hpp"
#include "core/handler/IHandler.hpp"
#include "core/simulation/MockInputChannel.hpp"
#include "core/simulation/MockOutputChannel.hpp"
#include <catch2/catch_test_macros.hpp>

namespace {

class DummyTestBackend : public Backend::IBackend {
public:
    void configure(const Backend::IConfig&) override { }
    std::unique_ptr<Backend::IInputChannel> createInputChannel(std::string_view name, const Backend::IConfig&) override
    {
        return std::make_unique<Core::Simulation::MockInputChannel>(std::string(name));
    }
    std::unique_ptr<Backend::IOutputChannel> createOutputChannel(std::string_view name, const Backend::IConfig&) override
    {
        return std::make_unique<Core::Simulation::MockOutputChannel>(std::string(name));
    }
};

class BackpressureEchoHandler : public Core::Handler::IHandler {
public:
    explicit BackpressureEchoHandler(Backend::IBackend& backend)
        : IHandler(backend)
    {
    }

    void setupChannels()
    {
        auto input = std::make_unique<Core::Simulation::MockInputChannel>("ingress");
        m_rawInput = input.get();
        backend().channels().registerInputChannel(std::move(input));

        auto output = std::make_unique<Core::Simulation::MockOutputChannel>("egress");
        m_rawOutput = output.get();
        backend().channels().registerOutputChannel(std::move(output));
    }

    Core::Simulation::MockInputChannel* rawInput() const { return m_rawInput; }
    Core::Simulation::MockOutputChannel* rawOutput() const { return m_rawOutput; }

private:
    Core::Simulation::MockInputChannel* m_rawInput { nullptr };
    Core::Simulation::MockOutputChannel* m_rawOutput { nullptr };
};

} // namespace

TEST_CASE("ChannelRegistry pauseAllInputs and resumeAllInputs control input channels", "[core][handler][backpressure]")
{
    DummyTestBackend backend;
    BackpressureEchoHandler handler(backend);
    handler.setupChannels();

    auto* input = handler.rawInput();
    auto* output = handler.rawOutput();
    REQUIRE(input != nullptr);
    REQUIRE(output != nullptr);

    REQUIRE_FALSE(backend.channels().isAnyIngressPaused());
    REQUIRE_FALSE(input->isIngressPaused());

    // Push 1 message to input
    input->pushMessage("hello");
    REQUIRE(input->pendingCount() == 1);

    // Pause all ingress
    backend.channels().pauseAllInputs();
    REQUIRE(backend.channels().isAnyIngressPaused());
    REQUIRE(input->isIngressPaused());

    // While paused, receiveSlot returns timeout
    Backend::BufferSlot slot;
    std::vector<std::byte> storage(1024);
    slot.buffer = Common::Compat::span<std::byte>(storage.data(), storage.size());

    auto result = input->receiveSlot(slot, std::chrono::milliseconds(1));
    REQUIRE_FALSE(result.isOk());
    REQUIRE(result.unwrapErr().is<Common::Net::ReceiveTimeout>());
    // Pending message was NOT consumed or dropped
    REQUIRE(input->pendingCount() == 1);

    // Resume all ingress
    backend.channels().resumeAllInputs();
    REQUIRE_FALSE(backend.channels().isAnyIngressPaused());
    REQUIRE_FALSE(input->isIngressPaused());

    // Now message is received cleanly
    result = input->receiveSlot(slot, std::chrono::milliseconds(5));
    REQUIRE(result.isOk());
    REQUIRE(slot.size == 5);
    REQUIRE(input->pendingCount() == 0);
}

TEST_CASE("MockOutputChannel enforces backpressure limits and status", "[core][simulation][backpressure]")
{
    Core::Simulation::MockOutputChannel out("test_out");
    out.setBackpressureLimits(3, 2); // capacity=3, high_watermark=2

    std::vector<std::byte> dummyPayload = { std::byte { 0x01 }, std::byte { 0x02 } };

    // 1st msg: below high watermark
    auto status1 = out.sendWithStatus(dummyPayload);
    REQUIRE(status1 == Backend::ChannelSendStatus::Success);
    REQUIRE(Backend::isAccepted(status1));
    REQUIRE(out.messageCount() == 1);

    // 2nd msg: hits high watermark (>= 2)
    auto status2 = out.sendWithStatus(dummyPayload);
    REQUIRE(status2 == Backend::ChannelSendStatus::HighWatermarkReached);
    REQUIRE(Backend::isAccepted(status2));
    REQUIRE(out.messageCount() == 2);

    // 3rd msg: hits capacity (3)
    auto status3 = out.sendWithStatus(dummyPayload);
    REQUIRE(status3 == Backend::ChannelSendStatus::HighWatermarkReached);
    REQUIRE(Backend::isAccepted(status3));
    REQUIRE(out.messageCount() == 3);

    // 4th msg: buffer full -> QueueFull
    auto status4 = out.sendWithStatus(dummyPayload);
    REQUIRE(status4 == Backend::ChannelSendStatus::QueueFull);
    REQUIRE_FALSE(Backend::isAccepted(status4));
    REQUIRE(out.messageCount() == 3); // Dropped, not recorded
}

TEST_CASE("Output channel send transparently coordinates ingress pause and resume", "[core][handler][backpressure]")
{
    DummyTestBackend backend;
    BackpressureEchoHandler handler(backend);
    handler.setupChannels();

    auto* input = handler.rawInput();
    auto* output = handler.rawOutput();
    REQUIRE(input != nullptr);
    REQUIRE(output != nullptr);

    output->setBackpressureLimits(5, 2); // capacity=5, high_watermark=2

    std::vector<std::byte> payload = { std::byte { 0xAA }, std::byte { 0xBB } };

    REQUIRE_FALSE(backend.channels().isAnyIngressPaused());
    REQUIRE_FALSE(input->isIngressPaused());

    // Standard send() msg 1 (count=1, < 2) - handler knows nothing about backpressure!
    bool ok1 = output->send(payload);
    REQUIRE(ok1);
    REQUIRE_FALSE(backend.channels().isAnyIngressPaused());
    REQUIRE_FALSE(input->isIngressPaused());

    // Standard send() msg 2 (count=2, >= high watermark) -> channel autonomously triggers pause!
    bool ok2 = output->send(payload);
    REQUIRE(ok2);
    REQUIRE(backend.channels().isAnyIngressPaused());
    REQUIRE(input->isIngressPaused());

    // Clear output channel
    output->clear();
    REQUIRE(output->messageCount() == 0);

    // Standard send() msg 3 after clear -> channel autonomously triggers resume!
    bool ok3 = output->send(payload);
    REQUIRE(ok3);
    REQUIRE_FALSE(backend.channels().isAnyIngressPaused());
    REQUIRE_FALSE(input->isIngressPaused());
}

TEST_CASE("Base Backend::IInputChannel provides atomic pauseIngress and resumeIngress state", "[core][handler][backpressure]")
{
    class MinimalInputChannel : public Backend::IInputChannel {
    public:
        using Backend::IInputChannel::IInputChannel;
        BytesResult receiveSlot(Backend::BufferSlot&, Timeout) override
        {
            return BytesResult::err(Common::Net::ReceiveTimeout { });
        }
    };

    MinimalInputChannel ch("minimal_in");
    CHECK_FALSE(ch.isIngressPaused());
    ch.pauseIngress();
    CHECK(ch.isIngressPaused());
    ch.resumeIngress();
    CHECK_FALSE(ch.isIngressPaused());
}
