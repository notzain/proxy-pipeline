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
        registerInputChannel(std::move(input));

        auto output = std::make_unique<Core::Simulation::MockOutputChannel>("egress");
        m_rawOutput = output.get();
        registerOutputChannel(std::move(output));
    }

    Core::Simulation::MockInputChannel* rawInput() const { return m_rawInput; }
    Core::Simulation::MockOutputChannel* rawOutput() const { return m_rawOutput; }

private:
    Core::Simulation::MockInputChannel* m_rawInput { nullptr };
    Core::Simulation::MockOutputChannel* m_rawOutput { nullptr };
};

} // namespace

TEST_CASE("IHandler pauseAllIngress and resumeAllIngress control input channels", "[core][handler][backpressure]")
{
    DummyTestBackend backend;
    BackpressureEchoHandler handler(backend);
    handler.setupChannels();

    auto* input = handler.rawInput();
    auto* output = handler.rawOutput();
    REQUIRE(input != nullptr);
    REQUIRE(output != nullptr);

    REQUIRE_FALSE(handler.isIngressPaused());
    REQUIRE_FALSE(input->isIngressPaused());

    // Push 1 message to input
    input->pushMessage("hello");
    REQUIRE(input->pendingCount() == 1);

    // Pause all ingress
    handler.pauseAllIngress();
    REQUIRE(handler.isIngressPaused());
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
    handler.resumeAllIngress();
    REQUIRE_FALSE(handler.isIngressPaused());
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

TEST_CASE("IHandler forwardWithBackpressure coordinates ingress pause and resume", "[core][handler][backpressure]")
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

    REQUIRE_FALSE(handler.isIngressPaused());
    REQUIRE_FALSE(input->isIngressPaused());

    // Send msg 1 (count=1, < 2)
    auto st1 = handler.forwardWithBackpressure(*output, payload);
    REQUIRE(st1 == Backend::ChannelSendStatus::Success);
    REQUIRE_FALSE(handler.isIngressPaused());
    REQUIRE_FALSE(input->isIngressPaused());

    // Send msg 2 (count=2, >= high watermark) -> automatically pauses ingress!
    auto st2 = handler.forwardWithBackpressure(*output, payload);
    REQUIRE(st2 == Backend::ChannelSendStatus::HighWatermarkReached);
    REQUIRE(handler.isIngressPaused());
    REQUIRE(input->isIngressPaused());

    // Clear output channel
    output->clear();
    REQUIRE(output->messageCount() == 0);

    // Send msg 3 after clear -> returns Success, automatically resumes ingress!
    auto st3 = handler.forwardWithBackpressure(*output, payload);
    REQUIRE(st3 == Backend::ChannelSendStatus::Success);
    REQUIRE_FALSE(handler.isIngressPaused());
    REQUIRE_FALSE(input->isIngressPaused());
}
