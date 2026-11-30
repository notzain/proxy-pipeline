#include "backend/message/EnvelopeEncoder.hpp"
#include "backend/message/IngressFrame.hpp"
#include "backend/message/MessageView.hpp"
#include "common/compat/Jthread.hpp"
#include "common/compat/Span.hpp"
#include "common/queue/ConcurrentQueue.hpp"
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <iterator>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

TEST_CASE("Common::Queue::ConcurrentQueue basic enqueue, dequeue, and move-only types", "[queue]")
{
    STATIC_REQUIRE(Common::Queue::QueueTraits::BLOCK_SIZE == 64);

    Common::Queue::ConcurrentQueue<std::unique_ptr<int>> q(16);
    Common::Queue::ProducerToken ptok(q);
    Common::Queue::ConsumerToken ctok(q);

    REQUIRE(q.enqueue(ptok, std::make_unique<int>(10)));
    REQUIRE(q.enqueue(ptok, std::make_unique<int>(20)));
    REQUIRE(q.enqueue(ptok, std::make_unique<int>(30)));

    std::unique_ptr<int> val;
    REQUIRE(q.try_dequeue(ctok, val));
    REQUIRE(val != nullptr);
    CHECK(*val == 10);

    REQUIRE(q.try_dequeue(ctok, val));
    REQUIRE(val != nullptr);
    CHECK(*val == 20);

    REQUIRE(q.try_dequeue(ctok, val));
    REQUIRE(val != nullptr);
    CHECK(*val == 30);

    CHECK_FALSE(q.try_dequeue(ctok, val));
}

TEST_CASE("Common::Queue::ConcurrentQueue multi-producer multi-consumer concurrent stress", "[queue][concurrency]")
{
    constexpr std::size_t NumProducers = 4;
    constexpr std::size_t NumConsumers = 4;
    constexpr std::size_t ItemsPerProducer = 10000;
    constexpr std::size_t TotalItems = NumProducers * ItemsPerProducer;

    Common::Queue::ConcurrentQueue<int> q(1024, NumProducers, 0);

    std::vector<Common::Compat::jthread> producers;
    producers.reserve(NumProducers);
    std::atomic<std::size_t> enqueueFailures { 0 };

    for (std::size_t p = 0; p < NumProducers; ++p) {
        producers.emplace_back([&q, &enqueueFailures, p]() {
            Common::Queue::ProducerToken ptok(q);
            for (std::size_t i = 0; i < ItemsPerProducer; ++i) {
                const int item = static_cast<int>(p * ItemsPerProducer + i);
                if (!q.enqueue(ptok, item)) {
                    enqueueFailures.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    std::vector<std::vector<int>> consumerResults(NumConsumers);
    std::vector<Common::Compat::jthread> consumers;
    consumers.reserve(NumConsumers);
    std::atomic<std::size_t> totalPopped { 0 };

    for (std::size_t c = 0; c < NumConsumers; ++c) {
        consumers.emplace_back([&q, &consumerResults, &totalPopped, c]() {
            Common::Queue::ConsumerToken ctok(q);
            std::array<int, 64> batch { };
            while (totalPopped.load(std::memory_order_relaxed) < TotalItems) {
                const std::size_t popped = q.try_dequeue_bulk(ctok, batch.data(), batch.size());
                if (popped > 0) {
                    consumerResults[c].insert(consumerResults[c].end(), batch.begin(), batch.begin() + popped);
                    totalPopped.fetch_add(popped, std::memory_order_relaxed);
                } else {
                    std::this_thread::yield();
                }
            }
        });
    }

    producers.clear();
    consumers.clear();

    CHECK(enqueueFailures.load() == 0);

    std::set<int> allReceived;
    for (const auto& res : consumerResults) {
        for (int v : res) {
            auto [_, inserted] = allReceived.insert(v);
            CHECK(inserted);
        }
    }

    CHECK(allReceived.size() == TotalItems);
}

TEST_CASE("Common::Queue::BlockingConcurrentQueue preserves per-producer FIFO with explicit tokens", "[queue][concurrency]")
{
    constexpr int Producers = 4;
    constexpr int PerProducer = 10000;
    constexpr std::size_t Total = static_cast<std::size_t>(Producers * PerProducer);

    Common::Queue::BlockingConcurrentQueue<int> q(256, Producers, 0);

    std::vector<Common::Compat::jthread> producerThreads;
    producerThreads.reserve(Producers);
    std::atomic<std::size_t> enqueueFailures { 0 };
    for (int p = 0; p < Producers; ++p) {
        producerThreads.emplace_back([&q, &enqueueFailures, p]() {
            Common::Queue::ProducerToken ptok(q);
            std::array<int, 4> batch { };
            for (int i = 0; i < PerProducer; i += 4) {
                for (int k = 0; k < 4; ++k) {
                    batch[static_cast<std::size_t>(k)] = p * PerProducer + i + k;
                }
                if (!q.enqueue_bulk(ptok, batch.data(), batch.size())) {
                    enqueueFailures.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    Common::Queue::ConsumerToken ctok(q);
    std::vector<int> all;
    all.reserve(Total);
    std::array<int, 64> batch { };
    while (all.size() < Total) {
        const std::size_t popped = q.wait_dequeue_bulk_timed(
            ctok,
            batch.data(),
            batch.size(),
            std::chrono::milliseconds(10));
        all.insert(all.end(), batch.begin(), batch.begin() + popped);
    }

    producerThreads.clear();

    CHECK(enqueueFailures.load() == 0);

    std::set<int> unique(all.begin(), all.end());
    CHECK(unique.size() == Total);

    std::vector<int> last(static_cast<std::size_t>(Producers), -1);
    for (int v : all) {
        const std::size_t p = static_cast<std::size_t>(v / PerProducer);
        CHECK(v > last[p]);
        last[p] = v;
    }
}

TEST_CASE("Common::Queue::BlockingConcurrentQueue preallocated try_enqueue_bulk and wait_dequeue_bulk_timed", "[queue]")
{
    Common::Queue::BlockingConcurrentQueue<int> q(128, 1, 0);
    Common::Queue::ProducerToken ptok(q);
    Common::Queue::ConsumerToken ctok(q);

    std::array<int, 8> out { };
    CHECK(q.wait_dequeue_bulk_timed(ctok, out.data(), out.size(), std::chrono::milliseconds(5)) == 0);

    std::array<int, 5> in { 10, 20, 30, 40, 50 };
    REQUIRE(q.try_enqueue_bulk(ptok, in.data(), in.size()));

    const std::size_t popped = q.wait_dequeue_bulk_timed(ctok, out.data(), out.size(), std::chrono::milliseconds(5));
    REQUIRE(popped == 5);
    CHECK(std::vector<int>(out.begin(), out.begin() + 5) == std::vector<int> { 10, 20, 30, 40, 50 });
}

TEST_CASE("Common::Queue::BlockingConcurrentQueue Backend::IngressFrame bulk round-trip", "[queue][frame]")
{
    Common::Queue::BlockingConcurrentQueue<Backend::IngressFrame> q(64, 1, 0);
    Common::Queue::ProducerToken ptok(q);
    Common::Queue::ConsumerToken ctok(q);

    const std::string msg0 = "direct-moodycamel-0";
    const std::string msg1 = "direct-moodycamel-1";

    std::array<Backend::IngressFrame, 2> inFrames;
    inFrames[0].assign(Common::Compat::span<const std::byte>(reinterpret_cast<const std::byte*>(msg0.data()), msg0.size()));
    inFrames[0].setChannelIndex(4);
    inFrames[1].assign(Common::Compat::span<const std::byte>(reinterpret_cast<const std::byte*>(msg1.data()), msg1.size()));
    inFrames[1].setChannelIndex(5);

    REQUIRE(q.try_enqueue_bulk(ptok, std::make_move_iterator(inFrames.data()), inFrames.size()));

    std::array<Backend::IngressFrame, 8> outFrames;
    const std::size_t popped = q.try_dequeue_bulk(ctok, outFrames.data(), outFrames.size());
    REQUIRE(popped == 2);
    CHECK(outFrames[0].channelIndex() == 4);
    CHECK(outFrames[1].channelIndex() == 5);
    CHECK(std::string(reinterpret_cast<const char*>(outFrames[0].payload().data()), outFrames[0].payload().size()) == msg0);
    CHECK(std::string(reinterpret_cast<const char*>(outFrames[1].payload().data()), outFrames[1].payload().size()) == msg1);
}

TEST_CASE("Backend::IngressFrame resolves MessageView cleanly across moves", "[queue][frame]")
{
    const std::string meta = "meta123";
    const std::string body = "payload456";
    auto wire = Backend::EnvelopeEncoder::pack(
        Backend::ProtocolId { 17 },
        Common::Compat::span<const std::byte>(reinterpret_cast<const std::byte*>(meta.data()), meta.size()),
        Common::Compat::span<const std::byte>(reinterpret_cast<const std::byte*>(body.data()), body.size()),
        777888999ULL);
    REQUIRE(wire.has_value());

    Backend::IngressFrame frame;
    frame.assign(*wire);

    auto resolved = frame.resolveMessageView();
    REQUIRE(resolved.has_value());
    CHECK(resolved->protocol() == Backend::ProtocolId { 17 });
    CHECK(resolved->timestampNs() == 777888999ULL);
    CHECK(resolved->metadata().size() == meta.size());
    CHECK(resolved->payload().size() == body.size());

    Backend::IngressFrame movedFrame(std::move(frame));
    auto movedResolved = movedFrame.resolveMessageView();
    REQUIRE(movedResolved.has_value());
    CHECK(movedResolved->protocol() == Backend::ProtocolId { 17 });
    CHECK(movedResolved->timestampNs() == 777888999ULL);
    std::string movedBody(reinterpret_cast<const char*>(movedResolved->payload().data()), movedResolved->payload().size());
    CHECK(movedBody == body);
}
