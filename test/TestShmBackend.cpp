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
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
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

TEST_CASE("ShmRingBuffer recovers unsettled inline, slab, and staged frames after consumer crash", "[shm][recovery]")
{
    const std::string testPath = "/tmp/test_shm_consumer_crash_recovery.dat";
    const auto cleanupFiles = [&]() {
        std::filesystem::remove(testPath);
        std::filesystem::remove(testPath + ".prod.lock");
        std::filesystem::remove(testPath + ".cons.lock");
    };
    cleanupFiles();

    const std::string inlineMsg = "in-flight-inline-payload";
    const std::string slabMsg(8192, 'B');
    const std::string stagedMsg(128 * 1024, 'C'); // Exceeds 64 KB slab -> Tier-3 staged file
    const std::string queuedMsg = "still-queued-after-crash";

    {
        ShmOutputChannel producer("prod", testPath, 8);
        REQUIRE(producer.isValid());
        REQUIRE(producer.sendWithStatus(::Backend::MessageView(Common::Memory::ByteView(inlineMsg)))
            == ::Backend::ChannelSendStatus::Success);
        REQUIRE(producer.sendWithStatus(::Backend::MessageView(Common::Memory::ByteView(slabMsg)))
            == ::Backend::ChannelSendStatus::Success);
        REQUIRE(producer.sendWithStatus(::Backend::MessageView(Common::Memory::ByteView(stagedMsg)))
            == ::Backend::ChannelSendStatus::Success);
        REQUIRE(producer.sendWithStatus(::Backend::MessageView(Common::Memory::ByteView(queuedMsg)))
            == ::Backend::ChannelSendStatus::Success);

        // Simulate a consumer process that pops 3 frames (inline, slab, staged) and crashes
        // before settling any of them (_exit bypasses destructors; OS kernel releases flock).
        const pid_t pid = ::fork();
        REQUIRE(pid >= 0);
        if (pid == 0) {
            ShmInputChannel crashingConsumer("cons_crash", testPath, 8);
            std::array<::Backend::IngressFrame, 3> inFlight;
            auto res = crashingConsumer.receiveBatch(
                Common::Compat::span<::Backend::IngressFrame>(inFlight.data(), inFlight.size()),
                std::chrono::milliseconds(200));
            if (!res.isOk() || res.unwrap() != 3) {
                ::_exit(2);
            }
            ::_exit(0); // Crash without settling frames or closing locks gracefully
        }

        int status = 0;
        REQUIRE(::waitpid(pid, &status, 0) == pid);
        REQUIRE(WIFEXITED(status));
        REQUIRE(WEXITSTATUS(status) == 0);

        // Restarted consumer must recover all 3 unsettled frames in FIFO order, then drain the 4th queued frame.
        ShmInputChannel recoveredConsumer("cons_recovered", testPath, 8);
        REQUIRE(recoveredConsumer.isValid());

        std::vector<std::string> received;
        std::array<::Backend::IngressFrame, 4> batch;
        while (received.size() < 4) {
            auto res = recoveredConsumer.receiveBatch(
                Common::Compat::span<::Backend::IngressFrame>(batch.data(), batch.size()),
                std::chrono::milliseconds(200));
            REQUIRE(res.isOk());
            const std::size_t count = res.unwrap();
            for (std::size_t i = 0; i < count; ++i) {
                auto view = batch[i].resolveMessageView();
                REQUIRE(view.has_value());
                received.emplace_back(
                    reinterpret_cast<const char*>(view->payload().data()),
                    view->payload().size());
                batch[i].ack();
            }
        }

        REQUIRE(received.size() == 4);
        CHECK(received[0] == inlineMsg);
        CHECK(received[1] == slabMsg);
        CHECK(received[2] == stagedMsg);
        CHECK(received[3] == queuedMsg);

        // Verify all slots and slab blocks were reclaimed (ring can accept a full 8-message burst).
        for (int i = 0; i < 8; ++i) {
            const auto status = producer.sendWithStatus(::Backend::MessageView(Common::Memory::ByteView(inlineMsg)));
            REQUIRE((status == ::Backend::ChannelSendStatus::Success
                || status == ::Backend::ChannelSendStatus::HighWatermarkReached));
        }
    }

    cleanupFiles();
}

TEST_CASE("ShmInputChannel skips single uncommitted slot from dead producer without dropping later messages", "[shm][recovery]")
{
    const std::string testPath = "/tmp/test_shm_producer_crash_recovery.dat";
    const auto cleanupFiles = [&]() {
        std::filesystem::remove(testPath);
        std::filesystem::remove(testPath + ".prod.lock");
        std::filesystem::remove(testPath + ".cons.lock");
    };
    cleanupFiles();

    const std::string msg0 = "before-crash";
    const std::string msg2 = "after-uncommitted-slot";

    // Step 1: Create ring and push msg0, leave slot 1 claimed (writeIndex=2, seq=1), and commit slot 2 (msg2).
    {
        ShmRingBuffer ring(testPath, 8, ShmRingRole::Unspecified);
        REQUIRE(ring.isValid());
        REQUIRE(ring.push(Common::Memory::ByteView(msg0), ::Backend::PayloadFormat::Raw));

        // Directly simulate a producer that claimed pos=1 (writeIndex 1 -> 2) and crashed before committing seq=2,
        // while another write committed pos=2 (writeIndex 2 -> 3, seq=3).
        Common::Io::UniqueFd fd(::open(testPath.c_str(), O_RDWR));
        REQUIRE(fd.isValid());
        struct stat st { };
        REQUIRE(::fstat(fd.get(), &st) == 0);
        void* mapped = ::mmap(nullptr, static_cast<std::size_t>(st.st_size), PROT_READ | PROT_WRITE, MAP_SHARED, fd.get(), 0);
        REQUIRE(mapped != MAP_FAILED);

        auto* header = reinterpret_cast<ShmHeader*>(mapped);
        header->writeIndex.store(2, std::memory_order_release); // pos=1 is now claimed but uncommitted (seq == 1)
        ::munmap(mapped, static_cast<std::size_t>(st.st_size));

        // Push msg2 at pos=2 (writeIndex 2 -> 3, seq=3)
        REQUIRE(ring.push(Common::Memory::ByteView(msg2), ::Backend::PayloadFormat::Raw));
    }

    // Case A: Consumer skips stuck slot 1 on timeout when no live producer exists, delivering msg0 and msg2.
    {
        ShmInputChannel consumer("cons", testPath, 8);
        REQUIRE(consumer.isValid());

        ::Backend::IngressFrame f0;
        REQUIRE(consumer.receiveFrame(f0, std::chrono::milliseconds(100)).isOk());
        CHECK(std::string(reinterpret_cast<const char*>(f0.payload().data()), f0.size()) == msg0);
        f0.ack();

        ::Backend::IngressFrame f2;
        REQUIRE(consumer.receiveFrame(f2, std::chrono::milliseconds(50)).isOk());
        CHECK(std::string(reinterpret_cast<const char*>(f2.payload().data()), f2.size()) == msg2);
        f2.ack();
    }

    // Case B: Restarted producer marks uncommitted slot as FlagAbandoned on attach so consumer skips it immediately.
    cleanupFiles();
    {
        ShmRingBuffer ring(testPath, 8, ShmRingRole::Unspecified);
        REQUIRE(ring.isValid());

        Common::Io::UniqueFd fd(::open(testPath.c_str(), O_RDWR));
        REQUIRE(fd.isValid());
        struct stat st { };
        REQUIRE(::fstat(fd.get(), &st) == 0);
        void* mapped = ::mmap(nullptr, static_cast<std::size_t>(st.st_size), PROT_READ | PROT_WRITE, MAP_SHARED, fd.get(), 0);
        REQUIRE(mapped != MAP_FAILED);
        auto* header = reinterpret_cast<ShmHeader*>(mapped);
        header->writeIndex.store(1, std::memory_order_release); // pos=0 claimed, uncommitted (seq == 0)
        ::munmap(mapped, static_cast<std::size_t>(st.st_size));

        REQUIRE(ring.push(Common::Memory::ByteView(msg2), ::Backend::PayloadFormat::Raw));
    }

    {
        // Restarted producer attaches (sole producer -> marks pos=0 as FlagAbandoned)
        ShmOutputChannel restartedProducer("prod_restarted", testPath, 8);
        ShmInputChannel consumer("cons2", testPath, 8);
        REQUIRE(restartedProducer.isValid());
        REQUIRE(consumer.isValid());

        ::Backend::IngressFrame frame;
        REQUIRE(consumer.receiveFrame(frame, std::chrono::milliseconds(100)).isOk());
        CHECK(std::string(reinterpret_cast<const char*>(frame.payload().data()), frame.size()) == msg2);
        frame.ack();
    }

    cleanupFiles();
}
