#include "backend/message/EnvelopeEncoder.hpp"
#include "backend/message/EnvelopeHeader.hpp"
#include "backend/message/MessageView.hpp"
#include "common/compat/Latch.hpp"
#include "common/compat/Span.hpp"
#include "common/io/UniqueFd.hpp"
#include "common/memory/ByteView.hpp"
#include "common/memory/MutableByteView.hpp"
#include "common/net/ISocketPoller.hpp"
#include "core/handler/ExecutionModel.hpp"
#include "core/handler/HandlerRunner.hpp"
#include "core/handler/IHandler.hpp"
#include "core/simulation/SimulationBackend.hpp"
#include "core/telemetry/MetricsRegistry.hpp"
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <fmt/core.h>
#include <limits>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using Common::Net::BatchResult;
using Common::Net::BytesResult;

class MockInputChannel : public Backend::IInputChannel {
public:
    MockInputChannel(std::string name, std::vector<std::string> messages, bool appendMalformed = false)
        : Backend::IInputChannel(std::move(name))
    {
        for (const auto& msg : messages) {
            auto env = Backend::EnvelopeEncoder::packRaw(Common::Compat::as_bytes(Common::Compat::span<const char>(msg.data(), msg.size()))).value();
            m_messages.emplace_back(reinterpret_cast<const char*>(env.data()), env.size());
        }
        if (appendMalformed) {
            m_messages.emplace_back("invalid envelope");
        }
    }

    BatchResult receiveBatch(
        Common::Compat::span<::Backend::IngressFrame> frames,
        Timeout) override
    {
        std::lock_guard lock(m_mutex);
        if (frames.empty()) {
            return BatchResult::err({ 0, Common::Net::ReceiveFailure { std::make_error_code(std::errc::invalid_argument) } });
        }
        std::size_t count = 0;
        while (count < frames.size() && m_index < m_messages.size()) {
            const auto& msg = m_messages[m_index++];
            frames[count].assign(Common::Compat::span<const std::byte>(reinterpret_cast<const std::byte*>(msg.data()), msg.size()));
            ++count;
        }
        return count > 0
            ? BatchResult::ok(count)
            : BatchResult::err({ 0, Common::Net::ReceiveTimeout { } });
    }

private:
    std::mutex m_mutex;
    std::vector<std::string> m_messages;
    std::size_t m_index { 0 };
};

class StatusInputChannel : public Backend::IInputChannel {
public:
    explicit StatusInputChannel(Common::Net::ReceiveError error)
        : m_error(std::move(error))
    {
    }

    BatchResult receiveBatch(Common::Compat::span<::Backend::IngressFrame> frames, Timeout) override
    {
        for (auto& frame : frames) {
            frame.reset();
        }
        return BatchResult::err({ 0, m_error });
    }

private:
    Common::Net::ReceiveError m_error;
};

class PartialFailureInputChannel : public Backend::IInputChannel {
public:
    BatchResult receiveBatch(Common::Compat::span<::Backend::IngressFrame> frames, Timeout) override
    {
        std::size_t received = 0;
        for (auto& frame : frames) {
            if (m_received) {
                frame.reset();
                return BatchResult::err({ received, Common::Net::ReceiveFailure { std::make_error_code(std::errc::io_error) } });
            }
            frame.assign(Common::Compat::span<const std::byte>(&m_byte, 1));
            m_received = true;
            ++received;
        }
        return BatchResult::ok(received);
    }

private:
    std::byte m_byte { 0x2a };
    bool m_received { false };
};

class StepWaitingInputChannel : public MockInputChannel {
public:
    StepWaitingInputChannel(std::string name, std::vector<std::string> messages, Common::Compat::latch& stepStarted)
        : MockInputChannel(std::move(name), std::move(messages))
        , m_stepStarted(stepStarted)
    {
    }

    BatchResult receiveBatch(
        Common::Compat::span<::Backend::IngressFrame> frames,
        Timeout timeout) override
    {
        if (!m_waited) {
            m_waited = true;
            m_stepStarted.wait();
        }
        return MockInputChannel::receiveBatch(frames, timeout);
    }

private:
    Common::Compat::latch& m_stepStarted;
    bool m_waited { false };
};

TEST_CASE("Input channel receive results distinguish data, timeout, closure, and errors", "[channel][receive]")
{
    std::array<std::byte, 8> buffer { };

    auto successfulResult = Common::Types::Result<int, std::string>::ok(42);
    REQUIRE(successfulResult.isOk());
    CHECK(successfulResult.unwrap() == 42);
    auto failedResult = Common::Types::Result<int, std::string>::err("failure");
    REQUIRE_FALSE(failedResult.isOk());
    CHECK(failedResult.unwrapErr() == "failure");

    ::Backend::IngressFrame frame { };

    StatusInputChannel timeoutChannel(Common::Net::ReceiveTimeout { });
    auto timeout = timeoutChannel.receiveFrame(frame, std::chrono::milliseconds(0));
    REQUIRE_FALSE(timeout.isOk());
    CHECK(timeout.unwrapErr().is<Common::Net::ReceiveTimeout>());

    StatusInputChannel closedChannel(Common::Net::ReceiveClosed { });
    auto closed = closedChannel.receiveFrame(frame, std::chrono::milliseconds(0));
    REQUIRE_FALSE(closed.isOk());
    CHECK(closed.unwrapErr().is<Common::Net::ReceiveClosed>());

    StatusInputChannel errorChannel(Common::Net::ReceiveFailure { std::make_error_code(std::errc::permission_denied) });
    auto error = errorChannel.receiveFrame(frame, std::chrono::milliseconds(0));
    REQUIRE_FALSE(error.isOk());
    const auto* receiveFailure = std::get_if<Common::Net::ReceiveFailure>(&error.unwrapErr());
    REQUIRE(receiveFailure != nullptr);
    CHECK(receiveFailure->code == std::make_error_code(std::errc::permission_denied));
    CHECK(error.unwrapErr().message() == std::make_error_code(std::errc::permission_denied).message());

    auto poller = Common::Net::createSocketPoller();
    auto closedPoller = poller->receive(-1, buffer, std::chrono::milliseconds(0));
    REQUIRE_FALSE(closedPoller.isOk());
    CHECK(closedPoller.unwrapErr().is<Common::Net::ReceiveClosed>());

    auto batchTimeout = timeoutChannel.receiveBatch(Common::Compat::span<::Backend::IngressFrame>(&frame, 1), std::chrono::milliseconds(0));
    REQUIRE_FALSE(batchTimeout.isOk());
    CHECK(batchTimeout.unwrapErr().cause.is<Common::Net::ReceiveTimeout>());
    auto batchError = errorChannel.receiveBatch(Common::Compat::span<::Backend::IngressFrame>(&frame, 1), std::chrono::milliseconds(0));
    REQUIRE_FALSE(batchError.isOk());
    const auto* batchReceiveFailure = std::get_if<Common::Net::ReceiveFailure>(&batchError.unwrapErr().cause);
    REQUIRE(batchReceiveFailure != nullptr);
    CHECK(batchReceiveFailure->code == std::make_error_code(std::errc::permission_denied));
    CHECK(batchError.unwrapErr().cause.message() == std::make_error_code(std::errc::permission_denied).message());

    PartialFailureInputChannel partialFailure;
    std::array<::Backend::IngressFrame, 2> frames { };
    auto partialResult = partialFailure.receiveBatch(frames, std::chrono::milliseconds(0));
    REQUIRE_FALSE(partialResult.isOk());
    CHECK(partialResult.unwrapErr().receivedCount == 1);
    const auto* partialReceiveFailure = std::get_if<Common::Net::ReceiveFailure>(&partialResult.unwrapErr().cause);
    REQUIRE(partialReceiveFailure != nullptr);
    CHECK(partialReceiveFailure->code == std::make_error_code(std::errc::io_error));
    CHECK(frames[0].size() == 1);
}

class MockOutputChannel : public Backend::IOutputChannel {
public:
    using Backend::IOutputChannel::send;
    using Backend::IOutputChannel::sendBatch;

    bool send(Common::Compat::span<const std::byte> message) override
    {
        std::lock_guard lock(m_mutex);
        rawSentBytes.emplace_back(message.begin(), message.end());
        auto optView = Backend::MessageView::from(message);
        std::string str = optView
            ? std::string(reinterpret_cast<const char*>(optView->payload().data()), optView->payload().size())
            : std::string(reinterpret_cast<const char*>(message.data()), message.size());
        sentMessages.push_back(str);
        return true;
    }

    std::mutex m_mutex;
    std::vector<std::string> sentMessages;
    std::vector<std::vector<std::byte>> rawSentBytes;
};

class TestChainedHandler : public Core::Handler::IHandler {
public:
    explicit TestChainedHandler(::Backend::IBackend& backend)
        : Core::Handler::IHandler(backend)
    {
    }

    void setRunner(Core::Handler::HandlerRunner* runner)
    {
        m_runner = runner;
    }

    void setOutChannel(Common::Memory::ObserverPtr<::Backend::IOutputChannel> out)
    {
        m_outChannel = out;
    }

    Backend::MessageResult onMessageReceived(std::string_view channelName, const Backend::MessageView& message) override
    {
        std::lock_guard lock(m_handlerMutex);
        std::string text(reinterpret_cast<const char*>(message.payload().data()), message.payload().size());
        receivedMessages.push_back(fmt::format("{}:{}", channelName, text));

        if (m_outChannel) {
            m_outChannel->send(message.rawBuffer());
        }

        m_count++;
        if (m_count >= 2 && m_runner) {
            m_runner->stop();
        }
        return Backend::Forwarded { };
    }

    std::mutex m_handlerMutex;
    std::vector<std::string> receivedMessages;

private:
    Core::Handler::HandlerRunner* m_runner { nullptr };
    Common::Memory::ObserverPtr<::Backend::IOutputChannel> m_outChannel;
    int m_count { 0 };
};

class TelemetryAccountingHandler : public Core::Handler::IHandler {
public:
    explicit TelemetryAccountingHandler(::Backend::IBackend& backend)
        : Core::Handler::IHandler(backend)
    {
    }

    void setRunner(Core::Handler::HandlerRunner* runner)
    {
        m_runner = runner;
    }

    Backend::MessageResult onMessageReceived(
        std::string_view,
        const Backend::MessageView&) override
    {
        receivedCount.fetch_add(1, std::memory_order_relaxed);
        m_runner->stop();
        return Backend::Consumed { };
    }

    std::atomic<std::size_t> receivedCount { 0 };

private:
    Core::Handler::HandlerRunner* m_runner { nullptr };
};

class SerializedAccessHandler : public Core::Handler::IHandler {
public:
    explicit SerializedAccessHandler(::Backend::IBackend& backend)
        : Core::Handler::IHandler(backend)
    {
    }

    void setRunner(Core::Handler::HandlerRunner* runner)
    {
        m_runner = runner;
    }

    void setStepStarted(Common::Compat::latch* stepStarted)
    {
        m_stepStarted = stepStarted;
    }

    Backend::MessageResult onMessageReceived(
        std::string_view,
        const Backend::MessageView&) override
    {
        recordWork(std::chrono::milliseconds(2));
        if (m_received.fetch_add(1, std::memory_order_relaxed) + 1 == 2 && m_runner) {
            m_runner->stop();
        }
        return Backend::Consumed { };
    }

    Core::Handler::StepAction step() override
    {
        if (m_stepStarted && m_firstStep.exchange(false, std::memory_order_relaxed)) {
            recordWork(std::chrono::milliseconds(20), m_stepStarted);
            return Core::Handler::RepeatAfter(std::chrono::milliseconds(10));
        }
        recordWork(std::chrono::milliseconds(1));
        return Core::Handler::RepeatAfter(std::chrono::milliseconds(10));
    }

    [[nodiscard]] std::size_t maxConcurrentCalls() const noexcept
    {
        return m_maxConcurrentCalls.load(std::memory_order_relaxed);
    }

    [[nodiscard]] std::size_t receivedCount() const noexcept
    {
        return m_received.load(std::memory_order_relaxed);
    }

private:
    void recordWork(std::chrono::milliseconds duration, Common::Compat::latch* stepStarted = nullptr)
    {
        const auto active = m_activeCalls.fetch_add(1, std::memory_order_acq_rel) + 1;
        auto maxActive = m_maxConcurrentCalls.load(std::memory_order_relaxed);
        while (active > maxActive
            && !m_maxConcurrentCalls.compare_exchange_weak(
                maxActive, active, std::memory_order_relaxed)) {
        }
        if (stepStarted) {
            stepStarted->count_down();
        }
        std::this_thread::sleep_for(duration);
        m_activeCalls.fetch_sub(1, std::memory_order_release);
    }

    Core::Handler::HandlerRunner* m_runner { nullptr };
    Common::Compat::latch* m_stepStarted { nullptr };
    std::atomic<bool> m_firstStep { true };
    std::atomic<std::size_t> m_activeCalls { 0 };
    std::atomic<std::size_t> m_maxConcurrentCalls { 0 };
    std::atomic<std::size_t> m_received { 0 };
};

class ParallelCallbacksHandler : public Core::Handler::IHandler {
public:
    explicit ParallelCallbacksHandler(::Backend::IBackend& backend)
        : Core::Handler::IHandler(backend)
    {
    }

    void setRunner(Core::Handler::HandlerRunner* runner)
    {
        m_runner = runner;
    }

    Backend::MessageResult onMessageReceived(
        std::string_view,
        const Backend::MessageView&) override
    {
        const auto active = m_activeCalls.fetch_add(1, std::memory_order_acq_rel) + 1;
        auto maxActive = m_maxConcurrentCalls.load(std::memory_order_relaxed);
        while (active > maxActive
            && !m_maxConcurrentCalls.compare_exchange_weak(
                maxActive, active, std::memory_order_relaxed)) {
        }

        {
            std::unique_lock lock(m_mutex);
            ++m_arrived;
            m_condition.notify_all();
            m_condition.wait_for(lock, std::chrono::seconds(1), [this] {
                return m_arrived == 2;
            });
        }

        m_activeCalls.fetch_sub(1, std::memory_order_release);
        if (m_received.fetch_add(1, std::memory_order_relaxed) + 1 == 2 && m_runner) {
            m_runner->stop();
        }
        return Backend::Consumed { };
    }

    [[nodiscard]] std::size_t maxConcurrentCalls() const noexcept
    {
        return m_maxConcurrentCalls.load(std::memory_order_relaxed);
    }

private:
    Core::Handler::HandlerRunner* m_runner { nullptr };
    std::atomic<std::size_t> m_activeCalls { 0 };
    std::atomic<std::size_t> m_maxConcurrentCalls { 0 };
    std::atomic<std::size_t> m_received { 0 };
    std::mutex m_mutex;
    std::condition_variable m_condition;
    std::size_t m_arrived { 0 };
};

} // namespace

TEST_CASE("IHandler visits input channels without exposing ownership storage", "[channel][core]")
{
    Core::Simulation::SimulationBackend backend;
    TestChainedHandler handler(backend);

    CHECK(handler.inputChannelCount() == 0);

    auto first = std::make_unique<MockInputChannel>("registered-first", std::vector<std::string> { });
    auto second = std::make_unique<MockInputChannel>("registered-second", std::vector<std::string> { });
    auto* firstPtr = first.get();
    auto* secondPtr = second.get();
    backend.channels().registerInputChannel(std::move(first));
    backend.channels().registerInputChannel(std::move(second));

    CHECK(handler.inputChannelCount() == 2);

    std::vector<std::string> names;
    std::vector<::Backend::IInputChannel*> channels;
    handler.forEachInputChannel([&](::Backend::IInputChannel& channel) {
        names.emplace_back(channel.name());
        channels.push_back(&channel);
    });

    CHECK(names == std::vector<std::string> { "registered-first", "registered-second" });
    REQUIRE(channels.size() == 2);
    CHECK(channels[0] == firstPtr);
    CHECK(channels[1] == secondPtr);
}

TEST_CASE("ChannelRegistry output channel registration and direct dispatch", "[channel][core]")
{
    Core::Simulation::SimulationBackend backend;
    auto mockChan = std::make_unique<MockOutputChannel>();
    auto* rawChan = mockChan.get();

    auto registered = backend.channels().registerOutputChannel(std::move(mockChan));
    CHECK(registered == rawChan);
    CHECK_THROWS_AS(backend.channels().registerOutputChannel(nullptr), std::invalid_argument);

    std::string msg = "Hello Sender";
    CHECK(registered->send(Common::Memory::ByteView(msg)));

    REQUIRE(rawChan->sentMessages.size() == 1);
    CHECK(rawChan->sentMessages[0] == "Hello Sender");
}

TEST_CASE("IHandler Sequential execution model", "[channel][core]")
{
    Core::Simulation::SimulationBackend backend;
    TestChainedHandler handler(backend);
    Core::Handler::HandlerRunner runner(handler);
    runner.setExecutionModel(Core::Handler::SequentialModel { });
    handler.setRunner(&runner);

    auto inChan1 = std::make_unique<MockInputChannel>("chan1", std::vector<std::string> { "msgA" });
    auto inChan2 = std::make_unique<MockInputChannel>("chan2", std::vector<std::string> { "msgB" });
    auto outChan = std::make_unique<MockOutputChannel>();
    auto* rawOutChan = outChan.get();

    backend.channels().registerInputChannel(std::move(inChan1));
    backend.channels().registerInputChannel(std::move(inChan2));
    handler.setOutChannel(backend.channels().registerOutputChannel(std::move(outChan)));

    runner.start();

    REQUIRE(handler.receivedMessages.size() == 2);
    CHECK(handler.receivedMessages[0] == "chan1:msgA");
    CHECK(handler.receivedMessages[1] == "chan2:msgB");

    REQUIRE(rawOutChan->sentMessages.size() == 2);
    CHECK(rawOutChan->sentMessages[0] == "msgA");
    CHECK(rawOutChan->sentMessages[1] == "msgB");
}

TEST_CASE("IHandler Dedicated thread execution model with async start", "[channel][core]")
{
    Core::Simulation::SimulationBackend backend;
    TestChainedHandler handler(backend);
    Core::Handler::HandlerRunner runner(handler);
    runner.setExecutionModel(Core::Handler::DedicatedThreadModel { });
    handler.setRunner(&runner);

    auto inChan1 = std::make_unique<MockInputChannel>("chan1", std::vector<std::string> { "msgA" });
    auto inChan2 = std::make_unique<MockInputChannel>("chan2", std::vector<std::string> { "msgB" });
    auto outChan = std::make_unique<MockOutputChannel>();
    auto* rawOutChan = outChan.get();

    backend.channels().registerInputChannel(std::move(inChan1));
    backend.channels().registerInputChannel(std::move(inChan2));
    handler.setOutChannel(backend.channels().registerOutputChannel(std::move(outChan)));

    runner.startAsync();
    runner.wait();

    REQUIRE(handler.receivedMessages.size() == 2);
    REQUIRE(rawOutChan->sentMessages.size() == 2);
}

TEST_CASE("IHandler ThreadPool execution model", "[channel][core]")
{
    Core::Simulation::SimulationBackend backend;
    TestChainedHandler handler(backend);
    Core::Handler::HandlerRunner runner(handler);
    runner.setExecutionModel(Core::Handler::ThreadPoolModel { .poolSize = 2 });
    handler.setRunner(&runner);

    auto inChan1 = std::make_unique<MockInputChannel>("chan1", std::vector<std::string> { "msgA" });
    auto inChan2 = std::make_unique<MockInputChannel>("chan2", std::vector<std::string> { "msgB" });
    auto outChan = std::make_unique<MockOutputChannel>();
    auto* rawOutChan = outChan.get();

    backend.channels().registerInputChannel(std::move(inChan1));
    backend.channels().registerInputChannel(std::move(inChan2));
    handler.setOutChannel(backend.channels().registerOutputChannel(std::move(outChan)));

    runner.startAsync();
    runner.wait();

    REQUIRE(handler.receivedMessages.size() == 2);
    REQUIRE(rawOutChan->sentMessages.size() == 2);
}

TEST_CASE("Ingress accounting is consistent across execution models", "[channel][core][telemetry]")
{
    auto& registry = Core::Telemetry::MetricsRegistry::instance();
    auto& ingressCounter = registry.counter("messages_ingress_total");
    auto& bytesCounter = registry.counter("bytes_ingress_total");
    auto& droppedCounter = registry.counter("messages_dropped_total");
    auto& latencyHistogram = registry.latencyHistogram("message_processing_duration_us");

    const auto initialIngress = ingressCounter.value();
    const auto initialBytes = bytesCounter.value();
    const auto initialDropped = droppedCounter.value();
    const auto initialLatency = latencyHistogram.count();

    const std::string payload = "valid";
    const auto expectedBytes = Backend::EnvelopeEncoder::packRaw(
        Common::Compat::as_bytes(Common::Compat::span<const char>(payload.data(), payload.size())))
                                   .value()
                                   .size();

    const std::array<Core::Handler::ExecutionModel, 3> models {
        Core::Handler::SequentialModel { },
        Core::Handler::DedicatedThreadModel { },
        Core::Handler::ThreadPoolModel { .poolSize = 2 }
    };

    for (const auto& model : models) {
        Core::Simulation::SimulationBackend backend;
        TelemetryAccountingHandler handler(backend);
        Core::Handler::HandlerRunner runner(handler);
        runner.setExecutionModel(model);
        handler.setRunner(&runner);
        backend.channels().registerInputChannel(std::make_unique<MockInputChannel>(
            "accounting", std::vector<std::string> { payload }, true));

        runner.startAsync();
        runner.wait();

        REQUIRE(handler.receivedCount.load(std::memory_order_relaxed) == 1);
    }

    CHECK(ingressCounter.value() - initialIngress == models.size());
    CHECK(bytesCounter.value() - initialBytes == expectedBytes * models.size());
    CHECK(droppedCounter.value() - initialDropped == models.size());
    CHECK(latencyHistogram.count() - initialLatency == models.size());
}

TEST_CASE("Parallel execution models can serialize handler callbacks and step", "[channel][core]")
{
    const std::array<Core::Handler::ExecutionModel, 2> models {
        Core::Handler::DedicatedThreadModel { .serializeHandlerAccess = true },
        Core::Handler::ThreadPoolModel {
            .poolSize = 2,
            .strictFifo = true,
            .serializeHandlerAccess = true }
    };

    for (const auto& model : models) {
        Core::Simulation::SimulationBackend backend;
        SerializedAccessHandler handler(backend);
        Core::Handler::HandlerRunner runner(handler);
        runner.setExecutionModel(model);
        handler.setRunner(&runner);
        Common::Compat::latch stepStarted(1);
        handler.setStepStarted(&stepStarted);
        backend.channels().registerInputChannel(std::make_unique<StepWaitingInputChannel>(
            "first", std::vector<std::string> { "one" }, stepStarted));
        backend.channels().registerInputChannel(std::make_unique<StepWaitingInputChannel>(
            "second", std::vector<std::string> { "two" }, stepStarted));

        runner.startAsync();
        runner.wait();

        CHECK(handler.receivedCount() == 2);
        CHECK(handler.maxConcurrentCalls() == 1);
    }
}

TEST_CASE("Parallel execution models remain concurrent by default", "[channel][core]")
{
    const std::array<Core::Handler::ExecutionModel, 2> models {
        Core::Handler::DedicatedThreadModel { },
        Core::Handler::ThreadPoolModel { .poolSize = 2 }
    };

    for (const auto& model : models) {
        Core::Simulation::SimulationBackend backend;
        ParallelCallbacksHandler handler(backend);
        Core::Handler::HandlerRunner runner(handler);
        runner.setExecutionModel(model);
        handler.setRunner(&runner);
        backend.channels().registerInputChannel(std::make_unique<MockInputChannel>(
            "first", std::vector<std::string> { "one" }));
        backend.channels().registerInputChannel(std::make_unique<MockInputChannel>(
            "second", std::vector<std::string> { "two" }));

        runner.startAsync();
        runner.wait();

        CHECK(handler.maxConcurrentCalls() == 2);
    }
}

TEST_CASE("Execution model configuration enables serialized handler access", "[channel][core]")
{
    Core::Config::Configuration config;
    config.set("execution.model", "thread_pool");
    config.set("execution.serialize_handler_access", "true");

    const auto model = Core::Handler::parseExecutionModel(config);
    REQUIRE(std::holds_alternative<Core::Handler::ThreadPoolModel>(model));
    CHECK(std::get<Core::Handler::ThreadPoolModel>(model).serializeHandlerAccess);
}

TEST_CASE("HandlerRunner stops safely after SIGTERM", "[channel][core][signal]")
{
    struct sigaction previousAction { };
    REQUIRE(sigaction(SIGTERM, nullptr, &previousAction) == 0);

    Core::Simulation::SimulationBackend backend;
    TestChainedHandler handler(backend);
    Core::Handler::HandlerRunner runner(handler);
    runner.setExecutionModel(Core::Handler::DedicatedThreadModel { });

    runner.startAsync();
    REQUIRE(runner.isRunning());
    REQUIRE(std::raise(SIGTERM) == 0);
    runner.wait();

    struct sigaction restoredAction { };
    REQUIRE(sigaction(SIGTERM, nullptr, &restoredAction) == 0);
    CHECK(restoredAction.sa_handler == previousAction.sa_handler);
    CHECK_FALSE(runner.isRunning());
}

TEST_CASE("Multiple HandlerRunners subscribe to process signals and stop together", "[channel][core][signal]")
{
    struct sigaction previousAction { };
    REQUIRE(sigaction(SIGINT, nullptr, &previousAction) == 0);

    Core::Simulation::SimulationBackend backend;
    TestChainedHandler activeHandler(backend);
    TestChainedHandler secondHandler(backend);
    Core::Handler::HandlerRunner activeRunner(activeHandler);
    Core::Handler::HandlerRunner secondRunner(secondHandler);
    activeRunner.setExecutionModel(Core::Handler::DedicatedThreadModel { });
    secondRunner.setExecutionModel(Core::Handler::DedicatedThreadModel { });

    activeRunner.startAsync();
    secondRunner.startAsync();
    REQUIRE(activeRunner.isRunning());
    REQUIRE(secondRunner.isRunning());

    REQUIRE(std::raise(SIGINT) == 0);
    activeRunner.wait();
    secondRunner.wait();

    struct sigaction restoredAction { };
    REQUIRE(sigaction(SIGINT, nullptr, &restoredAction) == 0);
    CHECK(restoredAction.sa_handler == previousAction.sa_handler);
    CHECK_FALSE(activeRunner.isRunning());
    CHECK_FALSE(secondRunner.isRunning());
}

TEST_CASE("Direct output channel multi-dispatch", "[channel][core]")
{
    auto chanA = std::make_unique<MockOutputChannel>();
    auto chanB = std::make_unique<MockOutputChannel>();
    auto* rawA = chanA.get();
    auto* rawB = chanB.get();

    std::vector<::Backend::IOutputChannel*> channels = { rawA, rawB };

    std::string msg = "Broadcast Message";
    Common::Memory::ByteView byteSpan(msg);

    std::size_t sentCount = 0;
    for (auto* ch : channels) {
        if (ch->send(byteSpan)) {
            sentCount++;
        }
    }

    CHECK(sentCount == 2);
    REQUIRE(rawA->sentMessages.size() == 1);
    CHECK(rawA->sentMessages[0] == "Broadcast Message");
    REQUIRE(rawB->sentMessages.size() == 1);
    CHECK(rawB->sentMessages[0] == "Broadcast Message");
}

TEST_CASE("MergeHandler redirects multiple input channels to single output channel", "[channel][core]")
{
    class MockMergeHandler : public Core::Handler::IHandler {
    public:
        explicit MockMergeHandler(::Backend::IBackend& backend)
            : Core::Handler::IHandler(backend)
        {
        }

        void setRunner(Core::Handler::HandlerRunner* runner)
        {
            m_runner = runner;
        }

        void setOutChannel(Common::Memory::ObserverPtr<::Backend::IOutputChannel> out)
        {
            m_outChannel = out;
        }

        Backend::MessageResult onMessageReceived(std::string_view, const Backend::MessageView& message) override
        {
            if (m_outChannel) {
                m_outChannel->send(message.rawBuffer());
            }
            m_count++;
            if (m_count >= 2 && m_runner) {
                m_runner->stop();
            }
            return Backend::Forwarded { };
        }

    private:
        Core::Handler::HandlerRunner* m_runner { nullptr };
        Common::Memory::ObserverPtr<::Backend::IOutputChannel> m_outChannel;
        std::atomic<int> m_count { 0 };
    };

    Core::Simulation::SimulationBackend backend;
    MockMergeHandler merge(backend);
    Core::Handler::HandlerRunner runner(merge);
    runner.setExecutionModel(Core::Handler::SequentialModel { });
    merge.setRunner(&runner);

    auto inA = std::make_unique<MockInputChannel>("in_a", std::vector<std::string> { "input1" });
    auto inB = std::make_unique<MockInputChannel>("in_b", std::vector<std::string> { "input2" });
    auto outChan = std::make_unique<MockOutputChannel>();
    auto* rawOut = outChan.get();

    backend.channels().registerInputChannel(std::move(inA));
    backend.channels().registerInputChannel(std::move(inB));
    merge.setOutChannel(backend.channels().registerOutputChannel(std::move(outChan)));

    runner.start();

    REQUIRE(rawOut->sentMessages.size() == 2);
}

#include "backend/uds/UdsDgramInputChannel.hpp"
#include "backend/uds/UdsDgramOutputChannel.hpp"
#include "backend/uds/UdsStreamHeader.hpp"
#include "backend/uds/UdsStreamInputChannel.hpp"
#include "backend/uds/UdsStreamOutputChannel.hpp"

TEST_CASE("UdsStreamHeader encodes and validates magic and payload length", "[channel][uds]")
{
    std::array<std::byte, Proxy::Backend::Uds::UdsStreamHeader::WireSize> buf { };
    Proxy::Backend::Uds::UdsStreamHeader { .payloadLength = 123456 }.encode(buf);

    const auto decoded = Proxy::Backend::Uds::UdsStreamHeader::decode(buf);
    REQUIRE(decoded.has_value());
    CHECK(decoded->payloadLength == 123456);

    buf[0] = std::byte { 0xFF };
    CHECK_FALSE(Proxy::Backend::Uds::UdsStreamHeader::decode(buf).has_value());
}

TEST_CASE("UDS Dgram Input and Output channels send and receive messages", "[channel][uds][dgram]")
{
    const std::string sockPath = "/tmp/test_proxy_dgram_channel.sock";
    Proxy::Backend::Uds::UdsDgramInputChannel inChannel("uds_in", sockPath);
    Proxy::Backend::Uds::UdsDgramOutputChannel outChannel("uds_out", sockPath);

    std::string testMsg = "Hello UDS Dgram IPC!";
    Common::Memory::ByteView sendSpan(testMsg);

    ::Backend::IngressFrame recvFrame { };
    auto timeoutResult = inChannel.receiveFrame(recvFrame, std::chrono::milliseconds(0));
    REQUIRE_FALSE(timeoutResult.isOk());
    CHECK(timeoutResult.unwrapErr().is<Common::Net::ReceiveTimeout>());

    REQUIRE(outChannel.send(sendSpan));

    auto result = inChannel.receiveFrame(recvFrame, std::chrono::milliseconds(500));
    REQUIRE(result.isOk());
    REQUIRE(result.unwrap() == testMsg.size());

    std::string receivedStr(reinterpret_cast<const char*>(recvFrame.payload().data()), recvFrame.size());
    CHECK(receivedStr == testMsg);
}

TEST_CASE("UDS Stream Input and Output channels send and receive messages", "[channel][uds][stream]")
{
    const std::string sockPath = "/tmp/test_proxy_channel.sock";
    Proxy::Backend::Uds::UdsStreamInputChannel inChannel("uds_in", sockPath);
    Proxy::Backend::Uds::UdsStreamOutputChannel outChannel("uds_out", sockPath);

    std::string testMsg = "Hello UDS IPC!";
    Common::Memory::ByteView sendSpan(testMsg);

    ::Backend::IngressFrame recvFrame { };
    auto timeoutResult = inChannel.receiveFrame(recvFrame, std::chrono::milliseconds(0));
    REQUIRE_FALSE(timeoutResult.isOk());
    CHECK(timeoutResult.unwrapErr().is<Common::Net::ReceiveTimeout>());

    REQUIRE(outChannel.send(sendSpan));

    auto result = inChannel.receiveFrame(recvFrame, std::chrono::milliseconds(500));
    REQUIRE(result.isOk());
    REQUIRE(result.unwrap() == testMsg.size());

    std::string receivedStr(reinterpret_cast<const char*>(recvFrame.payload().data()), recvFrame.size());
    CHECK(receivedStr == testMsg);
}

TEST_CASE("UDS Stream Input channel drains multiple packets via receiveBatch", "[channel][uds][stream][batch]")
{
    const std::string sockPath = "/tmp/test_proxy_uds_batch.sock";
    Proxy::Backend::Uds::UdsStreamInputChannel inChannel("uds_in", sockPath);
    Proxy::Backend::Uds::UdsStreamOutputChannel outChannel("uds_out", sockPath);

    constexpr std::size_t numMessages = 5;
    std::vector<std::string> sentMessages;
    for (std::size_t i = 0; i < numMessages; ++i) {
        std::string msg = fmt::format("Batch Message #{}", i);
        sentMessages.push_back(msg);
        REQUIRE(outChannel.send(Common::Memory::ByteView(msg)));
    }

    std::array<::Backend::IngressFrame, numMessages> frames;

    auto result = inChannel.receiveBatch(
        frames,
        std::chrono::milliseconds(500));

    REQUIRE(result.isOk());
    REQUIRE(result.unwrap() == numMessages);
    for (std::size_t i = 0; i < numMessages; ++i) {
        REQUIRE(frames[i].size() == sentMessages[i].size());
        std::string receivedStr(reinterpret_cast<const char*>(frames[i].payload().data()), frames[i].size());
        CHECK(receivedStr == sentMessages[i]);
    }
}

TEST_CASE("UDS stream channels transfer oversized payloads exceeding BufferPool block size and reconnect", "[channel][uds][stream][jumbo]")
{
    const std::string sockPath = "/tmp/test_proxy_uds_jumbo.sock";
    Proxy::Backend::Uds::UdsStreamInputChannel inChannel("uds_in", sockPath);

    // 256 KiB payload — far exceeds both macOS 2 KiB dgram limit and 64 KiB BufferPool block size
    constexpr std::size_t jumboSize = 256 * 1024;
    std::string jumboPayload(jumboSize, '\0');
    for (std::size_t i = 0; i < jumboSize; ++i) {
        jumboPayload[i] = static_cast<char>('A' + (i % 26));
    }

    {
        Proxy::Backend::Uds::UdsStreamOutputChannel outChannel("uds_out", sockPath);
        REQUIRE(outChannel.isReady());

        std::thread sender([&]() {
            REQUIRE(outChannel.send(Common::Memory::ByteView(jumboPayload)));
        });

        ::Backend::IngressFrame recvFrame { };
        auto result = inChannel.receiveFrame(recvFrame, std::chrono::milliseconds(2000));
        sender.join();

        REQUIRE(result.isOk());
        REQUIRE(result.unwrap() == jumboSize);
        CHECK(std::memcmp(recvFrame.payload().data(), jumboPayload.data(), jumboSize) == 0);
    }

    // Verify receiver transparently accepts a reconnected sender after previous sender closed
    {
        Proxy::Backend::Uds::UdsStreamOutputChannel outChannel2("uds_out_2", sockPath);
        REQUIRE(outChannel2.isReady());
        const std::string afterReconnect = "reconnected-uds-stream";
        REQUIRE(outChannel2.send(Common::Memory::ByteView(afterReconnect)));

        ::Backend::IngressFrame recvFrame { };
        auto result = inChannel.receiveFrame(recvFrame, std::chrono::milliseconds(1000));
        REQUIRE(result.isOk());
        REQUIRE(result.unwrap() == afterReconnect.size());
        std::string receivedStr(reinterpret_cast<const char*>(recvFrame.payload().data()), recvFrame.size());
        CHECK(receivedStr == afterReconnect);
    }
}

TEST_CASE("Execution models handle oversized jumbo messages exceeding 2048 bytes", "[channel][core][jumbo]")
{
    class JumboVerifyHandler : public Core::Handler::IHandler {
    public:
        explicit JumboVerifyHandler(::Backend::IBackend& backend)
            : Core::Handler::IHandler(backend)
        {
        }

        void setRunner(Core::Handler::HandlerRunner* runner)
        {
            m_runner = runner;
        }

        Backend::MessageResult onMessageReceived(std::string_view channelName, const Backend::MessageView& message) override
        {
            std::lock_guard lock(m_mutex);
            lastReceivedChannel = std::string(channelName);
            lastReceivedSize = message.payload().size();
            lastReceivedPayload = std::string(reinterpret_cast<const char*>(message.payload().data()), message.payload().size());
            m_count++;
            if (message.payload().size() > 2048 && m_runner) {
                m_runner->stop();
            }
            return Backend::Consumed { };
        }

        std::mutex m_mutex;
        std::string lastReceivedChannel;
        std::size_t lastReceivedSize { 0 };
        std::string lastReceivedPayload;

    private:
        Core::Handler::HandlerRunner* m_runner { nullptr };
        int m_count { 0 };
    };

    SECTION("ThreadPool execution model receives oversized 4096-byte packet")
    {
        Core::Simulation::SimulationBackend backend;
        JumboVerifyHandler handler(backend);
        Core::Handler::HandlerRunner runner(handler);
        runner.setExecutionModel(Core::Handler::ThreadPoolModel { .poolSize = 2 });
        handler.setRunner(&runner);

        // Generate a 4096-byte payload (exceeds 2048-byte default batch slot)
        std::string jumboPayload(4096, 'X');
        auto inChan = std::make_unique<MockInputChannel>("jumbo_in", std::vector<std::string> { jumboPayload });

        backend.channels().registerInputChannel(std::move(inChan));
        runner.startAsync();
        runner.wait();

        REQUIRE(handler.lastReceivedChannel == "jumbo_in");
        REQUIRE(handler.lastReceivedSize == 4096);
        CHECK(handler.lastReceivedPayload == jumboPayload);
    }

    SECTION("Dedicated thread model receives oversized 8192-byte packet")
    {
        Core::Simulation::SimulationBackend backend;
        JumboVerifyHandler handler(backend);
        Core::Handler::HandlerRunner runner(handler);
        runner.setExecutionModel(Core::Handler::DedicatedThreadModel { });
        handler.setRunner(&runner);

        std::string jumboPayload(8192, 'Y');
        auto inChan = std::make_unique<MockInputChannel>("jumbo_in", std::vector<std::string> { jumboPayload });

        backend.channels().registerInputChannel(std::move(inChan));
        runner.startAsync();
        runner.wait();

        REQUIRE(handler.lastReceivedChannel == "jumbo_in");
        REQUIRE(handler.lastReceivedSize == 8192);
        CHECK(handler.lastReceivedPayload == jumboPayload);
    }

    SECTION("Sequential model receives oversized 4096-byte packet")
    {
        Core::Simulation::SimulationBackend backend;
        JumboVerifyHandler handler(backend);
        Core::Handler::HandlerRunner runner(handler);
        runner.setExecutionModel(Core::Handler::SequentialModel { });
        handler.setRunner(&runner);

        std::string jumboPayload(4096, 'Z');
        auto inChan = std::make_unique<MockInputChannel>("jumbo_in", std::vector<std::string> { jumboPayload });

        backend.channels().registerInputChannel(std::move(inChan));
        runner.startAsync();
        runner.wait();

        REQUIRE(handler.lastReceivedChannel == "jumbo_in");
        REQUIRE(handler.lastReceivedSize == 4096);
        CHECK(handler.lastReceivedPayload == jumboPayload);
    }
}

TEST_CASE("Output channels send multiple messages via vectorized sendBatch", "[channel][egress][batch]")
{
    const std::string sockPath = "/tmp/test_proxy_uds_egress_batch.sock";
    Proxy::Backend::Uds::UdsStreamInputChannel inChannel("uds_in", sockPath);
    Proxy::Backend::Uds::UdsStreamOutputChannel outChannel("uds_out", sockPath);

    std::vector<std::string> messages = { "Batch1", "Batch2", "Batch3", "Batch4" };
    std::vector<Common::Compat::span<const std::byte>> messageSpans;
    messageSpans.reserve(messages.size());
    for (const auto& msg : messages) {
        messageSpans.emplace_back(Common::Memory::ByteView(msg));
    }

    std::size_t sent = outChannel.sendBatch(
        Common::Compat::span<const Common::Compat::span<const std::byte>>(messageSpans.data(), messageSpans.size()));
    REQUIRE(sent == messages.size());

    std::array<::Backend::IngressFrame, 4> frames;

    auto result = inChannel.receiveBatch(
        frames,
        std::chrono::milliseconds(500));

    REQUIRE(result.isOk());
    REQUIRE(result.unwrap() == messages.size());
    for (std::size_t i = 0; i < messages.size(); ++i) {
        std::string recStr(reinterpret_cast<const char*>(frames[i].payload().data()), frames[i].size());
        CHECK(recStr == messages[i]);
    }
}

TEST_CASE("ThreadPool execution model preserves strict FIFO message ordering per channel", "[channel][core][ordering]")
{
    class OrderVerifyHandler : public Core::Handler::IHandler {
    public:
        OrderVerifyHandler(::Backend::IBackend& backend, std::size_t expectedCount)
            : Core::Handler::IHandler(backend)
            , m_expectedCount(expectedCount)
        {
        }

        void setRunner(Core::Handler::HandlerRunner* runner)
        {
            m_runner = runner;
        }

        Backend::MessageResult onMessageReceived(std::string_view, const Backend::MessageView& message) override
        {
            std::lock_guard lock(m_mutex);
            received.emplace_back(reinterpret_cast<const char*>(message.payload().data()), message.payload().size());
            if (received.size() >= m_expectedCount && m_runner) {
                m_runner->stop();
            }
            return Backend::Consumed { };
        }

        std::mutex m_mutex;
        std::vector<std::string> received;

    private:
        Core::Handler::HandlerRunner* m_runner { nullptr };
        std::size_t m_expectedCount;
    };

    constexpr std::size_t kTotalMessages = 64;
    std::vector<std::string> expected;
    expected.reserve(kTotalMessages);
    for (std::size_t i = 0; i < kTotalMessages; ++i) {
        expected.push_back(fmt::format("seq_{}", i));
    }

    Core::Simulation::SimulationBackend backend;
    OrderVerifyHandler handler(backend, kTotalMessages);
    Core::Handler::HandlerRunner runner(handler);
    runner.setExecutionModel(Core::Handler::ThreadPoolModel { .poolSize = 4 });
    handler.setRunner(&runner);

    backend.channels().registerInputChannel(std::make_unique<MockInputChannel>("ordered_chan", expected));

    runner.startAsync();
    runner.wait();

    REQUIRE(handler.received.size() == kTotalMessages);
    CHECK(handler.received == expected);
}

TEST_CASE("EnvelopeHeader wire binary layout invariance", "[backend][envelope][layout]")
{
    // These static assertions guarantee that wire binary layout cannot silently shift
    STATIC_REQUIRE(sizeof(Backend::V1::EnvelopeHeader) == 22);
    STATIC_REQUIRE(sizeof(Backend::EnvelopeHeader) == 22);
    STATIC_REQUIRE(alignof(Backend::EnvelopeHeader) == 1);

    // Field offsets matching the canonical wire specification
    STATIC_REQUIRE(offsetof(Backend::EnvelopeHeader, magic) == 0);
    STATIC_REQUIRE(offsetof(Backend::EnvelopeHeader, version) == 2);
    STATIC_REQUIRE(offsetof(Backend::EnvelopeHeader, protocol) == 3);
    STATIC_REQUIRE(offsetof(Backend::EnvelopeHeader, metadataLength) == 4);
    STATIC_REQUIRE(offsetof(Backend::EnvelopeHeader, payloadLength) == 6);
    STATIC_REQUIRE(offsetof(Backend::EnvelopeHeader, timestampNs) == 14);

    // Canonical constants
    STATIC_REQUIRE(Backend::EnvelopeMagic == 0x5058);
    STATIC_REQUIRE(Backend::EnvelopeVersion == 1);
    STATIC_REQUIRE(Backend::V1::Version == 1);
}

TEST_CASE("writeEnvelopeHeader serializes valid wire header", "[backend][envelope]")
{
    std::array<std::byte, 22> buffer { };
    const auto protocol = Backend::RawProtocol;
    const std::uint16_t metaLen = 42;
    const std::uint64_t payloadLen = 1337;
    const std::uint64_t timestamp = 9876543210ULL;
    const auto timePoint = Common::Compat::fromEpochNs(timestamp);

    const std::size_t written = Backend::writeEnvelopeHeader(
        Common::Compat::span<std::byte>(buffer.data(), buffer.size()),
        protocol,
        metaLen,
        payloadLen,
        timePoint);

    REQUIRE(written == 22);

    // Verify small buffer bounds check
    std::array<std::byte, 21> smallBuffer { };
    REQUIRE(Backend::writeEnvelopeHeader(
                Common::Compat::span<std::byte>(smallBuffer.data(), smallBuffer.size()),
                protocol,
                metaLen,
                payloadLen,
                timePoint)
        == 0);

    // Verify parsed via MessageView::from with dummy payload and metadata appended
    std::vector<std::byte> fullFrame(22 + metaLen + payloadLen);
    std::memcpy(fullFrame.data(), buffer.data(), 22);
    auto optView = Backend::MessageView::from(fullFrame);
    REQUIRE(optView.has_value());
    CHECK(optView->version() == Backend::EnvelopeVersion);
    CHECK(optView->protocol() == protocol);
    CHECK(optView->metadata().size() == metaLen);
    CHECK(optView->payload().size() == payloadLen);
    CHECK(optView->timestampNs() == timestamp);

    // Verify rejection of invalid wire versions (version 99 and version 0)
    std::array<std::byte, 22> v2Buffer { };
    std::memcpy(v2Buffer.data(), buffer.data(), 22);
    v2Buffer[2] = static_cast<std::byte>(99);
    std::vector<std::byte> unsupportedFrame(22 + metaLen + payloadLen);
    std::memcpy(unsupportedFrame.data(), v2Buffer.data(), 22);
    CHECK_FALSE(Backend::MessageView::from(unsupportedFrame).has_value());

    std::array<std::byte, 22> v0Buffer { };
    std::memcpy(v0Buffer.data(), buffer.data(), 22);
    v0Buffer[2] = static_cast<std::byte>(0);
    std::vector<std::byte> v0Frame(22 + metaLen + payloadLen);
    std::memcpy(v0Frame.data(), v0Buffer.data(), 22);
    CHECK_FALSE(Backend::MessageView::from(v0Frame).has_value());

    // Verify UtcTimePoint overload and default timestamp parameter
    const auto beforeUtc = Common::Compat::nowUtc();
    const std::size_t writtenDefault = Backend::writeEnvelopeHeader(
        Common::Compat::span<std::byte>(buffer.data(), buffer.size()),
        protocol,
        metaLen,
        payloadLen);
    const auto afterUtc = Common::Compat::nowUtc();

    REQUIRE(writtenDefault == 22);
    std::memcpy(fullFrame.data(), buffer.data(), 22);
    auto optViewDefault = Backend::MessageView::from(fullFrame);
    REQUIRE(optViewDefault.has_value());
    CHECK(optViewDefault->timestampNs() >= Common::Compat::toEpochNs(beforeUtc));
    CHECK(optViewDefault->timestampNs() <= Common::Compat::toEpochNs(afterUtc));
}

TEST_CASE("Envelope packing and parsing enforce frame bounds", "[backend][envelope][hardening]")
{
    const std::size_t largePayloadSize = 65536;
    std::vector<std::byte> payload(largePayloadSize);
    auto largeFrame = Backend::EnvelopeEncoder::packRaw(payload);

    REQUIRE(largeFrame.has_value());
    REQUIRE(largeFrame->size() == sizeof(Backend::EnvelopeHeader) + largePayloadSize);
    CHECK(Backend::MessageView::from(*largeFrame).has_value());

    std::vector<std::byte> smallDestination(largeFrame->size() - 1);
    CHECK(Backend::EnvelopeEncoder::packInto(smallDestination, Backend::RawProtocol, { }, payload) == 0);

    std::vector<std::byte> oversizedMetadata(std::size_t { std::numeric_limits<std::uint16_t>::max() } + 1);
    CHECK_FALSE(Backend::EnvelopeEncoder::pack(
        Backend::RawProtocol,
        Common::Compat::span<const std::byte>(oversizedMetadata),
        Common::Compat::span<const std::byte> { })
            .has_value());

    std::vector<std::byte> malformedHeader(sizeof(Backend::EnvelopeHeader));
    REQUIRE(Backend::writeEnvelopeHeader(
                malformedHeader,
                Backend::RawProtocol,
                0,
                std::numeric_limits<std::uint32_t>::max())
        == sizeof(Backend::EnvelopeHeader));
    CHECK_FALSE(Backend::MessageView::from(malformedHeader).has_value());

    auto trailingBytes = Backend::EnvelopeEncoder::packRaw({ }).value();
    trailingBytes.push_back(std::byte { 0 });
    CHECK_FALSE(Backend::MessageView::from(trailingBytes).has_value());
}

TEST_CASE("MessageView preserves version and unparsed metadata across withPayload", "[backend][envelope][compatibility]")
{
    const std::vector<std::byte> originalMeta = {
        std::byte { 0x01 }, std::byte { 0x02 }, std::byte { 0xAA }, std::byte { 0xBB },
        std::byte { 0xDE }, std::byte { 0xAD }, std::byte { 0xBE }, std::byte { 0xEF }
    };
    const std::vector<std::byte> originalPayload = { std::byte { 'O' }, std::byte { 'L' }, std::byte { 'D' } };
    const std::uint64_t ingressTimestamp = 1234567890ULL;

    auto packed = Backend::EnvelopeEncoder::pack(
        Backend::RawProtocol,
        Common::Compat::span<const std::byte>(originalMeta.data(), originalMeta.size()),
        Common::Compat::span<const std::byte>(originalPayload.data(), originalPayload.size()),
        ingressTimestamp);
    REQUIRE(packed.has_value());

    auto view = Backend::MessageView::from(*packed);
    REQUIRE(view.has_value());
    CHECK(view->version() == Backend::EnvelopeVersion);
    CHECK(view->metadata().size() == originalMeta.size());
    CHECK(std::memcmp(view->metadata().data(), originalMeta.data(), originalMeta.size()) == 0);

    // Rebound view with new mutated payload (intermediate processing hop)
    const std::vector<std::byte> newPayload = { std::byte { 'N' }, std::byte { 'E' }, std::byte { 'W' }, std::byte { '!' } };
    auto reboundView = view->withPayload(Common::Compat::span<const std::byte>(newPayload.data(), newPayload.size()));

    CHECK(reboundView.version() == view->version());
    CHECK(reboundView.protocol() == view->protocol());
    CHECK(reboundView.timestampNs() == view->timestampNs());
    CHECK(reboundView.payload().size() == newPayload.size());
    CHECK(reboundView.metadata().size() == originalMeta.size());
    CHECK(std::memcmp(reboundView.metadata().data(), originalMeta.data(), originalMeta.size()) == 0);

    // Pack rebound view and verify downstream unpacks identical metadata
    auto repacked = Backend::EnvelopeEncoder::withPayload(*view, Common::Compat::span<const std::byte>(newPayload.data(), newPayload.size()));
    REQUIRE(repacked.has_value());

    auto downstreamView = Backend::MessageView::from(*repacked);
    REQUIRE(downstreamView.has_value());
    CHECK(downstreamView->version() == Backend::EnvelopeVersion);
    CHECK(downstreamView->protocol() == Backend::RawProtocol);
    CHECK(downstreamView->timestampNs() == ingressTimestamp);
    CHECK(downstreamView->payload().size() == newPayload.size());
    CHECK(downstreamView->metadata().size() == originalMeta.size());
    CHECK(std::memcmp(downstreamView->metadata().data(), originalMeta.data(), originalMeta.size()) == 0);
}

TEST_CASE("Output channels take zero-copy fast path when MessageView has wire envelope", "[backend][envelope][zerocopy]")
{
    const std::vector<std::byte> meta = { std::byte { 0xDE }, std::byte { 0xAD } };
    const std::vector<std::byte> payload = { std::byte { 'P' }, std::byte { 'A' }, std::byte { 'S' }, std::byte { 'S' } };
    auto packed = Backend::EnvelopeEncoder::pack(
        Backend::RawProtocol,
        Common::Compat::span<const std::byte>(meta.data(), meta.size()),
        Common::Compat::span<const std::byte>(payload.data(), payload.size()),
        999ULL);
    REQUIRE(packed.has_value());

    auto parsedView = Backend::MessageView::from(*packed);
    REQUIRE(parsedView.has_value());
    REQUIRE(parsedView->isEnveloped());

    MockOutputChannel channel;
    REQUIRE(channel.send(*parsedView));
    REQUIRE(channel.rawSentBytes.size() == 1);

    // Verify byte-exact bitwise equality of the forwarded raw frame (zero-copy fast path)
    const auto& sentRaw = channel.rawSentBytes.front();
    REQUIRE(sentRaw.size() == packed->size());
    CHECK(std::memcmp(sentRaw.data(), packed->data(), packed->size()) == 0);

    // Batch zero-copy forwarding
    std::vector<Backend::MessageView> batch = { *parsedView, *parsedView };
    channel.rawSentBytes.clear();
    REQUIRE(channel.sendBatch(batch) == 2);
    REQUIRE(channel.rawSentBytes.size() == 2);
    CHECK(std::memcmp(channel.rawSentBytes[0].data(), packed->data(), packed->size()) == 0);
    CHECK(std::memcmp(channel.rawSentBytes[1].data(), packed->data(), packed->size()) == 0);
}

TEST_CASE("Output channels handle large MessageViews and reject oversized metadata without throwing", "[backend][envelope][hardening]")
{
    MockOutputChannel output;
    std::vector<std::byte> payload(65664);
    Backend::MessageView largeMessage { Common::Compat::span<const std::byte>(payload) };
    CHECK(output.send(largeMessage));
    REQUIRE(output.sentMessages.size() == 1);

    std::vector<std::byte> oversizedMeta(std::size_t { std::numeric_limits<std::uint16_t>::max() } + 1);
    Backend::MessageView invalidMetaMessage(
        { },
        { },
        0,
        Backend::RawProtocol,
        Common::Compat::span<const std::byte>(oversizedMeta));
    CHECK_FALSE(output.send(invalidMetaMessage));
    CHECK(output.sentMessages.size() == 1);
}

TEST_CASE("Socket poller rejects truncated datagrams", "[channel][receive][hardening]")
{
    Common::Io::UniqueFd receiver(::socket(AF_INET, SOCK_DGRAM, 0));
    REQUIRE(receiver);

    sockaddr_in localAddress { };
    localAddress.sin_family = AF_INET;
    localAddress.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    localAddress.sin_port = 0;
    REQUIRE(::bind(
                receiver.get(),
                reinterpret_cast<const sockaddr*>(&localAddress),
                sizeof(localAddress))
        == 0);

    socklen_t addressLength = sizeof(localAddress);
    REQUIRE(::getsockname(receiver.get(), reinterpret_cast<sockaddr*>(&localAddress), &addressLength) == 0);

    Common::Io::UniqueFd sender(::socket(AF_INET, SOCK_DGRAM, 0));
    REQUIRE(sender);

    constexpr char payload[] = "oversized-datagram";
    REQUIRE(::sendto(
                sender.get(),
                payload,
                sizeof(payload),
                0,
                reinterpret_cast<const sockaddr*>(&localAddress),
                sizeof(localAddress))
        == static_cast<ssize_t>(sizeof(payload)));

    auto poller = Common::Net::createSocketPoller();
    std::array<std::byte, 4> destination { };
    auto result = poller->receive(receiver.get(), destination, std::chrono::milliseconds(100));

    REQUIRE_FALSE(result.isOk());
    const auto* failure = std::get_if<Common::Net::ReceiveFailure>(&result.unwrapErr());
    REQUIRE(failure != nullptr);
    CHECK(failure->code == std::make_error_code(std::errc::message_size));

    REQUIRE(::sendto(
                sender.get(),
                payload,
                sizeof(payload),
                0,
                reinterpret_cast<const sockaddr*>(&localAddress),
                sizeof(localAddress))
        == static_cast<ssize_t>(sizeof(payload)));

    Common::Net::PollerBufferSlot pollerSlot { destination };
    auto batchResult = poller->receiveBatch(
        receiver.get(),
        Common::Compat::span<Common::Net::PollerBufferSlot>(&pollerSlot, 1),
        std::chrono::milliseconds(100));
    REQUIRE_FALSE(batchResult.isOk());
    CHECK(pollerSlot.truncated);
    CHECK(pollerSlot.size == 0);
}
