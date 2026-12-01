#include "backend/shm/ShmBackend.hpp"
#include "backend/shm/ShmInputChannel.hpp"
#include "backend/shm/ShmOutputChannel.hpp"
#include "backend/shm/ShmRingBuffer.hpp"
#include "common/compat/Jthread.hpp"
#include "common/compat/Latch.hpp"
#include "common/io/UniqueFd.hpp"
#include "common/memory/ByteView.hpp"
#include "core/config/Configuration.hpp"
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace Proxy::Backend::Shm;

TEST_CASE("ShmRingBuffer: Basic Operations and FIFO Invariants", "[shm]")
{
    const std::string testPath = "/tmp/test_shm_ring_basic.dat";
    std::filesystem::remove(testPath);

    {
        ShmRingBuffer ring(testPath, 8);
        REQUIRE(ring.isValid());
        REQUIRE(ring.empty());
        REQUIRE(ring.size() == 0);

        std::string msg1 = "Hello Kernel Bypass";
        REQUIRE(ring.push(Common::Memory::ByteView(msg1)));
        REQUIRE(ring.size() == 1);
        REQUIRE(!ring.empty());

        ::Backend::IngressFrame frame;
        std::size_t popped = ring.popFrame(frame);
        REQUIRE(popped == msg1.size());
        std::string recovered(reinterpret_cast<const char*>(frame.payload().data()), popped);
        REQUIRE(recovered == msg1);
        frame.ack();
        REQUIRE(ring.empty());
        REQUIRE(ring.size() == 0);
    }

    std::filesystem::remove(testPath);
}

TEST_CASE("ShmRingBuffer: Ring Wrap-Around and Backpressure", "[shm]")
{
    const std::string testPath = "/tmp/test_shm_ring_wrap.dat";
    std::filesystem::remove(testPath);

    {
        constexpr std::size_t capacity = 4;
        ShmRingBuffer ring(testPath, capacity);
        REQUIRE(ring.isValid());

        // Fill capacity
        for (std::size_t i = 0; i < capacity; ++i) {
            std::string msg = "Item_" + std::to_string(i);
            REQUIRE(ring.push(Common::Memory::ByteView(msg)));
        }

        REQUIRE(ring.full());
        REQUIRE(ring.size() == capacity);

        // Additional push must be rejected when full
        std::string overflow = "Overflow";
        REQUIRE(!ring.push(Common::Memory::ByteView(overflow)));

        // Pop all items and verify FIFO order
        for (std::size_t i = 0; i < capacity; ++i) {
            ::Backend::IngressFrame frame;
            std::size_t bytes = ring.popFrame(frame);
            std::string recovered(reinterpret_cast<const char*>(frame.payload().data()), bytes);
            REQUIRE(recovered == "Item_" + std::to_string(i));
        }
        REQUIRE(ring.empty());

        // Now push across wrap-around boundary
        for (std::size_t i = 0; i < 20; ++i) {
            std::string msg = "Wrapped_" + std::to_string(i);
            REQUIRE(ring.push(Common::Memory::ByteView(msg)));

            ::Backend::IngressFrame frame;
            std::size_t bytes = ring.popFrame(frame);
            std::string recovered(reinterpret_cast<const char*>(frame.payload().data()), bytes);
            REQUIRE(recovered == msg);
        }
    }

    std::filesystem::remove(testPath);
}

TEST_CASE("ShmRingBuffer: Vectorized Batch Operations", "[shm]")
{
    const std::string testPath = "/tmp/test_shm_ring_batch.dat";
    std::filesystem::remove(testPath);

    {
        ShmRingBuffer ring(testPath, 16);
        REQUIRE(ring.isValid());

        std::vector<std::string> messages = {
            "Packet 0", "Packet 1", "Packet 2", "Packet 3",
            "Packet 4", "Packet 5", "Packet 6", "Packet 7"
        };

        std::vector<Common::Compat::span<const std::byte>> messageSpans;
        for (const auto& msg : messages) {
            messageSpans.emplace_back(Common::Memory::ByteView(msg));
        }

        std::size_t pushed = ring.pushBatch(messageSpans);
        REQUIRE(pushed == messages.size());
        REQUIRE(ring.size() == messages.size());

        std::array<::Backend::IngressFrame, 8> frames;

        std::size_t popped = ring.popBatch(frames);
        REQUIRE(popped == messages.size());

        for (std::size_t i = 0; i < popped; ++i) {
            std::string rec(reinterpret_cast<const char*>(frames[i].payload().data()), frames[i].size());
            REQUIRE(rec == messages[i]);
            frames[i].ack();
        }
        REQUIRE(ring.empty());
    }

    std::filesystem::remove(testPath);
}

TEST_CASE("ShmRingBuffer restricts file permissions and rejects incompatible mappings", "[shm][hardening]")
{
    const std::string testPath = "/tmp/test_shm_ring_hardening.dat";
    std::filesystem::remove(testPath);

    {
        ShmRingBuffer ring(testPath, 4);
        REQUIRE(ring.isValid());
    }

    struct stat status { };
    REQUIRE(::stat(testPath.c_str(), &status) == 0);
    CHECK((status.st_mode & 0777) == 0600);

    {
        Common::Io::UniqueFd fd(::open(testPath.c_str(), O_RDWR));
        REQUIRE(fd);
        const uint32_t invalidCapacity = 3;
        REQUIRE(::pwrite(
                    fd.get(),
                    &invalidCapacity,
                    sizeof(invalidCapacity),
                    static_cast<off_t>(offsetof(ShmHeader, capacity)))
            == static_cast<ssize_t>(sizeof(invalidCapacity)));
    }

    {
        ShmRingBuffer ring(testPath, 4);
        CHECK_FALSE(ring.isValid());
    }

    std::filesystem::remove(testPath);
}

TEST_CASE("ShmRingBuffer rejects corrupted slot lengths and does not truncate to destination", "[shm][hardening]")
{
    const std::string corruptPath = "/tmp/test_shm_ring_corrupt_slot.dat";
    std::filesystem::remove(corruptPath);

    {
        ShmRingBuffer ring(corruptPath, 4);
        REQUIRE(ring.isValid());
        std::array<std::byte, 8> message { };
        REQUIRE(ring.push(message));

        Common::Io::UniqueFd fd(::open(corruptPath.c_str(), O_RDWR));
        REQUIRE(fd);
        const auto invalidLength = static_cast<uint32_t>(ShmRingBuffer::MaxPayloadBytes + 1);
        const auto lengthOffset = sizeof(ShmHeader) + offsetof(ShmSlot, length);
        REQUIRE(::pwrite(fd.get(), &invalidLength, sizeof(invalidLength), static_cast<off_t>(lengthOffset))
            == static_cast<ssize_t>(sizeof(invalidLength)));

        ::Backend::IngressFrame frame;
        CHECK(ring.popFrame(frame) == 0);
        CHECK_FALSE(ring.isValid());
    }
    std::filesystem::remove(corruptPath);
}

TEST_CASE("ShmInputChannel and ShmOutputChannel: End-to-End Inter-Channel Communication", "[shm]")
{
    const std::string testPath = "/tmp/test_shm_channel_e2e.dat";
    std::filesystem::remove(testPath);

    {
        ShmOutputChannel out("shm_out", testPath, 32);
        ShmInputChannel in("shm_in", testPath, 32);

        REQUIRE(out.isValid());
        REQUIRE(in.isValid());

        // Single message send and receiveFrame
        std::string payload = "<trade id=\"42\" symbol=\"AAPL\" qty=\"100\"/>";
        REQUIRE(out.send(Common::Memory::ByteView(payload)));

        ::Backend::IngressFrame rxFrame;
        auto receiveResult = in.receiveFrame(rxFrame, std::chrono::milliseconds(50));
        REQUIRE(receiveResult.isOk());
        REQUIRE(receiveResult.unwrap() == payload.size());
        std::string recovered(reinterpret_cast<const char*>(rxFrame.payload().data()), rxFrame.size());
        REQUIRE(recovered == payload);
        rxFrame.ack();

        // Vectorized batch send and receiveBatch
        std::vector<std::string> batchMsgs = { "MsgA", "MsgB", "MsgC", "MsgD" };
        std::vector<Common::Compat::span<const std::byte>> batchSpans;
        for (const auto& m : batchMsgs) {
            batchSpans.emplace_back(Common::Memory::ByteView(m));
        }

        std::size_t sentCount = out.sendBatch(batchSpans);
        REQUIRE(sentCount == batchMsgs.size());

        std::array<::Backend::IngressFrame, 4> frames;

        auto batchResult = in.receiveBatch(frames, std::chrono::milliseconds(50));
        REQUIRE(batchResult.isOk());
        REQUIRE(batchResult.unwrap() == batchMsgs.size());
        for (std::size_t i = 0; i < batchResult.unwrap(); ++i) {
            std::string rec(reinterpret_cast<const char*>(frames[i].payload().data()), frames[i].size());
            REQUIRE(rec == batchMsgs[i]);
            frames[i].ack();
        }
    }

    std::filesystem::remove(testPath);
}

TEST_CASE("ShmBackend: Factory and Dynamic Channel Creation", "[shm]")
{
    auto config = Core::Config::Configuration::fromJson(R"({
  "shm": { "path": "/tmp/test_shm_backend_default.dat" },
  "channel": {
    "alpha": { "path": "/tmp/test_shm_alpha.dat" },
    "beta": { "dest_path": "/tmp/test_shm_beta.dat" }
  }
})");
    REQUIRE(config.has_value());

    ShmBackend backend;
    backend.configure(*config);

    auto inChan = backend.createInputChannel("alpha", *config);
    REQUIRE(inChan != nullptr);

    auto outChan = backend.createOutputChannel("beta", *config);
    REQUIRE(outChan != nullptr);

    std::filesystem::remove("/tmp/test_shm_alpha.dat");
    std::filesystem::remove("/tmp/test_shm_beta.dat");
}

TEST_CASE("ShmRingBuffer: Concurrent multi-thread creation and lock-first initialization race", "[shm][concurrency]")
{
    const std::string testPath = "/tmp/test_shm_concurrent_init_race.dat";
    std::filesystem::remove(testPath);

    constexpr std::size_t NumOpeners = 8;
    Common::Compat::latch startGate(NumOpeners);
    std::atomic<std::size_t> validCount { 0 };

    {
        std::vector<Common::Compat::jthread> threads;
        threads.reserve(NumOpeners);
        for (std::size_t i = 0; i < NumOpeners; ++i) {
            threads.emplace_back([&]() {
                startGate.arrive_and_wait();
                ShmRingBuffer ring(testPath, 16);
                if (ring.isValid()) {
                    validCount.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
    }

    CHECK(validCount.load() == NumOpeners);
    std::filesystem::remove(testPath);
}

TEST_CASE("ShmInputChannel: Zero-copy leased reception with SettlementToken releases ring slot on settlement", "[shm][zerocopy][lease]")
{
    const std::string testPath = "/tmp/test_shm_zerocopy_leased_ring.dat";
    std::filesystem::remove(testPath);

    {
        constexpr std::size_t capacity = 4;
        ShmOutputChannel out("shm_out", testPath, capacity);
        ShmInputChannel in("shm_in", testPath, capacity);

        REQUIRE(out.isValid());
        REQUIRE(in.isValid());

        // Fill all 4 slots in the ring buffer
        for (std::size_t i = 0; i < capacity; ++i) {
            std::string msg = "ZeroCopySlot_" + std::to_string(i);
            REQUIRE(out.send(Common::Memory::ByteView(msg)));
        }

        // Receive all 4 slots using IngressFrames (zero-copy leased mode, 0 scratch buffer allocated)
        std::array<::Backend::IngressFrame, 4> leasedFrames { };
        auto batchResult = in.receiveBatch(leasedFrames, std::chrono::milliseconds(50));
        REQUIRE(batchResult.isOk());
        REQUIRE(batchResult.unwrap() == capacity);

        for (std::size_t i = 0; i < capacity; ++i) {
            CHECK(leasedFrames[i].isActive());
            CHECK(leasedFrames[i].format() == ::Backend::PayloadFormat::Enveloped);
            auto view = leasedFrames[i].payload();
            std::string recovered(reinterpret_cast<const char*>(view.data()), view.size());
            CHECK(recovered == "ZeroCopySlot_" + std::to_string(i));

            // Settle lease to release the SHM slot sequence back to the ring buffer
            leasedFrames[i].ack();
            CHECK_FALSE(leasedFrames[i].isActive());
        }

        // Verify that settling the leases recycled all 4 ring slots so a new batch of 4 can be pushed
        for (std::size_t i = 0; i < capacity; ++i) {
            std::string msg = "RecycledSlot_" + std::to_string(i);
            REQUIRE(out.send(Common::Memory::ByteView(msg)));
        }

        for (auto& frame : leasedFrames) {
            frame.reset();
        }
        auto secondBatch = in.receiveBatch(leasedFrames, std::chrono::milliseconds(50));
        REQUIRE(secondBatch.isOk());
        REQUIRE(secondBatch.unwrap() == capacity);
        for (std::size_t i = 0; i < capacity; ++i) {
            auto view = leasedFrames[i].payload();
            std::string recovered(reinterpret_cast<const char*>(view.data()), view.size());
            CHECK(recovered == "RecycledSlot_" + std::to_string(i));
            leasedFrames[i].ack();
        }
    }

    std::filesystem::remove(testPath);
}

TEST_CASE("ShmOutputChannel and ShmInputChannel transport 4KB, 10KB, and 64KB payloads", "[shm][large-payload]")
{
    const std::string testPath = "/tmp/test_shm_large_payload.dat";
    std::filesystem::remove(testPath);

    {
        constexpr std::size_t capacity = 8;
        ShmInputChannel in("large_in", testPath, capacity);
        ShmOutputChannel out("large_out", testPath, capacity);
        REQUIRE(in.isValid());
        REQUIRE(out.isValid());

        const std::array<std::size_t, 3> payloadSizes = { 4096, 10240, 65535 };
        for (std::size_t idx = 0; idx < payloadSizes.size(); ++idx) {
            std::string payload(payloadSizes[idx], static_cast<char>('A' + idx));
            REQUIRE(out.sendWithStatus(Common::Memory::ByteView(payload)) == ::Backend::ChannelSendStatus::Success);

            ::Backend::IngressFrame frame;
            auto recvRes = in.receiveFrame(frame, std::chrono::milliseconds(50));
            REQUIRE(recvRes.isOk());
            REQUIRE(frame.isActive());
            REQUIRE(frame.payload().size() == payloadSizes[idx]);

            std::string recovered(reinterpret_cast<const char*>(frame.payload().data()), frame.payload().size());
            CHECK(recovered == payload);
            frame.ack();
            CHECK_FALSE(frame.isActive());
        }

        // Verify slab block recycling across more messages than DefaultSlabCapacity (64)
        for (std::size_t iter = 0; iter < ShmRingBuffer::DefaultSlabCapacity + 16; ++iter) {
            std::string payload(10240, static_cast<char>('0' + (iter % 10)));
            REQUIRE(out.sendWithStatus(Common::Memory::ByteView(payload)) == ::Backend::ChannelSendStatus::Success);

            ::Backend::IngressFrame frame;
            auto recvRes = in.receiveFrame(frame, std::chrono::milliseconds(50));
            REQUIRE(recvRes.isOk());
            REQUIRE(frame.payload().size() == 10240);
            frame.ack();
        }
    }

    std::filesystem::remove(testPath);
}

TEST_CASE("ShmRingBuffer preserves PayloadFormat::Raw across inline and slab tiers", "[shm][format]")
{
    const std::string testPath = "/tmp/test_shm_payload_format.dat";
    std::filesystem::remove(testPath);

    {
        ShmRingBuffer ring(testPath, 8);
        REQUIRE(ring.isValid());

        // Tier 1 (inline <= 1976 B)
        const std::string smallRaw = "raw-inline-payload";
        REQUIRE(ring.push(Common::Memory::ByteView(smallRaw), ::Backend::PayloadFormat::Raw));
        ::Backend::IngressFrame smallFrame;
        REQUIRE(ring.popFrame(smallFrame) == smallRaw.size());
        CHECK(smallFrame.format() == ::Backend::PayloadFormat::Raw);
        smallFrame.ack();

        // Tier 2 (indirect slab > 1976 B, <= 64 KB)
        const std::string slabRaw(8192, 'S');
        REQUIRE(ring.push(Common::Memory::ByteView(slabRaw), ::Backend::PayloadFormat::Raw));
        ::Backend::IngressFrame slabFrame;
        REQUIRE(ring.popFrame(slabFrame) == slabRaw.size());
        CHECK(slabFrame.format() == ::Backend::PayloadFormat::Raw);
        slabFrame.ack();
    }

    std::filesystem::remove(testPath);
}

TEST_CASE("ShmSlotLease keeps mapping alive across ShmRingBuffer move and destruction", "[shm][lease][lifetime]")
{
    const std::string testPath = "/tmp/test_shm_lease_lifetime.dat";
    std::filesystem::remove(testPath);

    const std::string inlineMsg = "in-flight-inline-message";
    const std::string slabMsg(4096, 'L');
    ::Backend::IngressFrame inlineFrame;
    ::Backend::IngressFrame slabFrame;

    {
        ShmRingBuffer ring(testPath, 8);
        REQUIRE(ring.isValid());
        REQUIRE(ring.push(Common::Memory::ByteView(inlineMsg), ::Backend::PayloadFormat::Raw));
        REQUIRE(ring.push(Common::Memory::ByteView(slabMsg), ::Backend::PayloadFormat::Raw));

        REQUIRE(ring.popFrame(inlineFrame) == inlineMsg.size());
        REQUIRE(ring.popFrame(slabFrame) == slabMsg.size());

        // Move the ring while both frames are still leased
        ShmRingBuffer movedRing(std::move(ring));
        REQUIRE(movedRing.isValid());
    }
    // Both ShmRingBuffer instances are now destroyed; frames must still read valid bytes and settle safely
    REQUIRE(inlineFrame.isActive());
    REQUIRE(slabFrame.isActive());
    CHECK(std::string(reinterpret_cast<const char*>(inlineFrame.payload().data()), inlineFrame.size()) == inlineMsg);
    CHECK(std::string(reinterpret_cast<const char*>(slabFrame.payload().data()), slabFrame.size()) == slabMsg);

    inlineFrame.ack();
    slabFrame.ack();
    CHECK_FALSE(inlineFrame.isActive());
    CHECK_FALSE(slabFrame.isActive());

    std::filesystem::remove(testPath);
}

TEST_CASE("ShmInputChannel wakes promptly when producer pushes on another thread", "[shm][signaler]")
{
    const std::string testPath = "/tmp/test_shm_signaler_wakeup.dat";
    std::filesystem::remove(testPath);

    {
        ShmInputChannel in("sig_in", testPath, 8);
        ShmOutputChannel out("sig_out", testPath, 8);
        REQUIRE(in.isValid());
        REQUIRE(out.isValid());

        const std::string payload = "wakeup-payload";
        Common::Compat::jthread producer([&]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            (void)out.send(Common::Memory::ByteView(payload));
        });

        ::Backend::IngressFrame frame;
        const auto res = in.receiveFrame(frame, std::chrono::milliseconds(500));
        REQUIRE(res.isOk());
        CHECK(std::string(reinterpret_cast<const char*>(frame.payload().data()), frame.size()) == payload);
        frame.ack();
    }

    std::filesystem::remove(testPath);
}
