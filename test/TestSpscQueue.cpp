#include "backend/message/IngressFrame.hpp"
#include "backend/message/EnvelopeEncoder.hpp"
#include "backend/message/MessageView.hpp"
#include "common/compat/Jthread.hpp"
#include "common/compat/Span.hpp"
#include "common/compat/StopToken.hpp"
#include "common/queue/SpscQueue.hpp"
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <numeric>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {

template <typename Queue>
std::vector<int> drainAll(Queue& q, std::size_t expected)
{
    std::vector<int> out;
    while (out.size() < expected) {
        q.drainContiguous(64, [&](Common::Compat::span<const int> s) { out.insert(out.end(), s.begin(), s.end()); });
    }
    return out;
}

} // namespace

TEST_CASE("Common::Queue::SpscQueue preserves FIFO order across many wrap-arounds", "[spsc]")
{
    Common::Queue::SpscQueue<int, 8> q;
    int next = 0;
    std::vector<int> received;
    for (int round = 0; round < 100; ++round) {
        REQUIRE(q.pushBatch(5, [&](int& slot, std::size_t) { slot = next++; }));
        auto got = drainAll(q, 5);
        received.insert(received.end(), got.begin(), got.end());
    }
    std::vector<int> expected(500);
    std::iota(expected.begin(), expected.end(), 0);
    CHECK(received == expected);
    CHECK(q.empty());
}

TEST_CASE("Common::Queue::SpscQueue drainContiguous splits at the physical ring boundary", "[spsc]")
{
    Common::Queue::SpscQueue<int, 4> q;
    REQUIRE(q.pushBatch(3, [](int& s, std::size_t i) { s = static_cast<int>(i); }));
    drainAll(q, 3); // head = tail = 3

    REQUIRE(q.pushBatch(4, [](int& s, std::size_t i) { s = 10 + static_cast<int>(i); }));
    REQUIRE(q.size() == 4);

    std::vector<std::size_t> sliceSizes;
    std::vector<int> values;
    while (!q.empty()) {
        q.drainContiguous(16, [&](Common::Compat::span<const int> s) {
            sliceSizes.push_back(s.size());
            values.insert(values.end(), s.begin(), s.end());
        });
    }
    CHECK(sliceSizes == std::vector<std::size_t> { 1, 3 });
    CHECK(values == std::vector<int> { 10, 11, 12, 13 });
}

TEST_CASE("Common::Queue::SpscQueue minimum power-of-two capacity (2) works at the mask boundary", "[spsc]")
{
    Common::Queue::SpscQueue<int, 2> q;
    STATIC_REQUIRE(decltype(q)::Mask == 1);
    for (int i = 0; i < 50; ++i) {
        REQUIRE(q.pushBatch(2, [&](int& s, std::size_t k) { s = i * 2 + static_cast<int>(k); }));
        auto got = drainAll(q, 2);
        CHECK(got == std::vector<int> { i * 2, i * 2 + 1 });
    }
}

TEST_CASE("Common::Queue::SpscQueue rejects invalid batch sizes", "[spsc]")
{
    Common::Queue::SpscQueue<int, 4> q;
    CHECK_FALSE(q.pushBatch(0, [](int&, std::size_t) { }));
    CHECK_FALSE(q.pushBatch(5, [](int&, std::size_t) { }));
    CHECK(q.empty());
}

TEST_CASE("Common::Queue::SpscQueue tryPushBatch never blocks or partially invokes the producer", "[spsc]")
{
    Common::Queue::SpscQueue<int, 4> q;
    REQUIRE(q.pushBatch(3, [](int& slot, std::size_t i) { slot = static_cast<int>(i); }));

    bool producerCalled = false;
    CHECK_FALSE(q.tryPushBatch(2, [&](int&, std::size_t) { producerCalled = true; }));
    CHECK_FALSE(producerCalled);

    REQUIRE(q.tryPushBatch(1, [&](int& slot, std::size_t) {
        producerCalled = true;
        slot = 9;
    }));
    CHECK(producerCalled);
    CHECK(drainAll(q, 4) == std::vector<int> { 0, 1, 2, 9 });
}

TEST_CASE("Common::Queue::SpscQueue producer blocks when full and resumes after drain", "[spsc]")
{
    Common::Queue::SpscQueue<int, 4> q;
    REQUIRE(q.pushBatch(4, [](int& s, std::size_t i) { s = static_cast<int>(i); }));

    std::atomic<bool> pushed { false };
    Common::Compat::jthread producer([&] {
        q.pushBatch(2, [](int& s, std::size_t i) { s = 100 + static_cast<int>(i); });
        pushed = true;
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_FALSE(pushed.load());

    auto first = drainAll(q, 4);
    producer.join();
    CHECK(pushed.load());
    CHECK(first == std::vector<int> { 0, 1, 2, 3 });
    CHECK(drainAll(q, 2) == std::vector<int> { 100, 101 });
}

TEST_CASE("Common::Queue::SpscQueue serializes simultaneous multi-producer pushes without loss", "[spsc][concurrency]")
{
    constexpr int producers = 4;
    constexpr int perProducer = 20000;
    Common::Queue::SpscQueue<int, 256> q;

    std::vector<Common::Compat::jthread> threads;
    for (int p = 0; p < producers; ++p) {
        threads.emplace_back([&q, p] {
            for (int i = 0; i < perProducer; i += 4) {
                q.pushBatch(4, [&](int& s, std::size_t k) { s = p * perProducer + i + static_cast<int>(k); });
            }
        });
    }

    auto all = drainAll(q, producers * perProducer);
    threads.clear();

    std::set<int> unique(all.begin(), all.end());
    CHECK(unique.size() == static_cast<std::size_t>(producers * perProducer));

    // Per-producer ordering must be preserved
    std::vector<int> last(producers, -1);
    for (int v : all) {
        int p = v / perProducer;
        CHECK(v > last[p]);
        last[p] = v;
    }
}

TEST_CASE("Common::Queue::SpscQueue stop() wakes a blocked consumer", "[spsc][cancellation]")
{
    Common::Queue::SpscQueue<int, 8> q;
    Common::Compat::stop_source src;
    std::atomic<bool> returned { false };

    Common::Compat::jthread consumer([&] {
        while (!src.stop_requested()) {
            q.drainContiguous(8, [](Common::Compat::span<const int>) { }, src.get_token());
        }
        returned = true;
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    CHECK(src.request_stop());
    q.stop();
    consumer.join();
    CHECK(returned.load());
}

TEST_CASE("Common::Queue::SpscQueue stop() wakes a producer blocked on a full queue", "[spsc][cancellation]")
{
    Common::Queue::SpscQueue<int, 2> q;
    REQUIRE(q.pushBatch(2, [](int& s, std::size_t) { s = 0; }));

    Common::Compat::stop_source src;
    std::atomic<int> result { -1 };
    Common::Compat::jthread producer([&] {
        result = q.pushBatch(1, [](int& s, std::size_t) { s = 1; }, src.get_token()) ? 1 : 0;
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    CHECK(src.request_stop());
    q.stop();
    producer.join();
    CHECK(result.load() == 0);
    CHECK(q.size() == 2);
}

TEST_CASE("Common::Queue::SpscQueue pushInPlace exposes contiguous slots and publishes only filled count", "[spsc][inplace]")
{
    Common::Queue::SpscQueue<int, 8> q;

    std::size_t exposed = 0;
    auto n = q.pushInPlace(16, [&](Common::Compat::span<int> slots) {
        exposed = slots.size();
        slots[0] = 7;
        slots[1] = 8;
        return std::size_t { 2 };
    });
    CHECK(exposed == 8); // bounded by capacity
    CHECK(n == 2);
    CHECK(q.size() == 2);

    // Filler returning 0 publishes nothing
    CHECK(q.pushInPlace(4, [](Common::Compat::span<int>) { return std::size_t { 0 }; }) == 0);
    CHECK(q.size() == 2);

    CHECK(drainAll(q, 2) == std::vector<int> { 7, 8 });
}

TEST_CASE("Common::Queue::SpscQueue pushInPlace span is bounded by the physical ring end", "[spsc][inplace]")
{
    Common::Queue::SpscQueue<int, 8> q;
    REQUIRE(q.pushBatch(6, [](int& s, std::size_t) { s = 0; }));
    drainAll(q, 6); // tail index = 6

    std::size_t exposed = 0;
    q.pushInPlace(8, [&](Common::Compat::span<int> slots) {
        exposed = slots.size();
        for (auto& s : slots) {
            s = 1;
        }
        return slots.size();
    });
    CHECK(exposed == 2);
}

TEST_CASE("Common::Queue::SpscQueue tryPushInPlace returns nullopt when another producer holds the lock", "[spsc][inplace]")
{
    Common::Queue::SpscQueue<int, 8> q;
    std::atomic<bool> holding { false };
    std::atomic<bool> release { false };

    Common::Compat::jthread holder([&] {
        q.pushInPlace(1, [&](Common::Compat::span<int> slots) {
            holding = true;
            while (!release) {
                std::this_thread::yield();
            }
            slots[0] = 1;
            return std::size_t { 1 };
        });
    });

    while (!holding) {
        std::this_thread::yield();
    }
    auto res = q.tryPushInPlace(1, [](Common::Compat::span<int> slots) { slots[0] = 2; return std::size_t { 1 }; });
    CHECK_FALSE(res.has_value());

    release = true;
    holder.join();

    res = q.tryPushInPlace(1, [](Common::Compat::span<int> slots) { slots[0] = 2; return std::size_t { 1 }; });
    REQUIRE(res.has_value());
    CHECK(*res == 1);
    CHECK(drainAll(q, 2) == std::vector<int> { 1, 2 });
}

TEST_CASE("Common::Queue::SpscQueue Backend::IngressFrame round-trip via assign", "[spsc][inplace]")
{
    Common::Queue::SpscQueue<Backend::IngressFrame, 4> q;
    const std::string payload = "zero-copy payload";

    q.pushInPlace(1, [&](Common::Compat::span<Backend::IngressFrame> slots) {
        slots[0].assign(
            Common::Compat::span<const std::byte>(
                reinterpret_cast<const std::byte*>(payload.data()),
                payload.size()));
        slots[0].setChannelIndex(3);
        return std::size_t { 1 };
    });

    std::string gotPayload;
    std::uint16_t gotChannelIdx = 0;
    q.drainContiguous(4, [&](Common::Compat::span<const Backend::IngressFrame> frames) {
        auto p = frames[0].payload();
        gotPayload.assign(reinterpret_cast<const char*>(p.data()), p.size());
        gotChannelIdx = frames[0].channelIndex();
    });
    CHECK(gotChannelIdx == 3);
    CHECK(gotPayload == payload);
}

TEST_CASE("Backend::IngressFrame resolves MessageView cleanly across moves", "[spsc][frame]")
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

    // Moving the frame preserves the payload span for downstream resolution
    Backend::IngressFrame movedFrame(std::move(frame));
    auto movedResolved = movedFrame.resolveMessageView();
    REQUIRE(movedResolved.has_value());
    CHECK(movedResolved->protocol() == Backend::ProtocolId { 17 });
    CHECK(movedResolved->timestampNs() == 777888999ULL);
    std::string movedBody(reinterpret_cast<const char*>(movedResolved->payload().data()), movedResolved->payload().size());
    CHECK(movedBody == body);
}

TEST_CASE("Common::Queue::SpscQueue single-producer lockless pushBatch with Backend::IngressFrame", "[spsc][frame]")
{
    Common::Queue::SpscQueue<Backend::IngressFrame, 8> q;
    const std::string msg0 = "lockless-spsc-payload-0";
    const std::string msg1 = "lockless-spsc-payload-1";

    REQUIRE(q.tryPushBatchSingleProducer(2, [&](Backend::IngressFrame& slot, std::size_t idx) {
        const auto& src = (idx == 0) ? msg0 : msg1;
        slot.assign(Common::Compat::span<const std::byte>(reinterpret_cast<const std::byte*>(src.data()), src.size()));
        slot.setChannelIndex(static_cast<std::uint16_t>(idx + 10));
    }));

    std::size_t count = 0;
    q.drainContiguous(8, [&](Common::Compat::span<const Backend::IngressFrame> frames) {
        REQUIRE(frames.size() == 2);
        for (std::size_t i = 0; i < frames.size(); ++i) {
            CHECK(frames[i].channelIndex() == i + 10);
            std::string got(reinterpret_cast<const char*>(frames[i].payload().data()), frames[i].payload().size());
            CHECK(got == ((i == 0) ? msg0 : msg1));
            ++count;
        }
    });
    CHECK(count == 2);
}
