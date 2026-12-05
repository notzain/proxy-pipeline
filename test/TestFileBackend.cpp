#include "backend/file/FileInputChannel.hpp"
#include "backend/file/FileOutputChannel.hpp"
#include "backend/message/IngressFrame.hpp"
#include "common/memory/BufferPool.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <numeric>
#include <thread>
#include <vector>

namespace {

struct TempDirGuard {
    std::filesystem::path dir;

    explicit TempDirGuard(const char* name)
        : dir(std::filesystem::temp_directory_path() / name)
    {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
    }

    ~TempDirGuard()
    {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

std::size_t countRegularFiles(const std::filesystem::path& dir)
{
    std::error_code ec;
    std::size_t count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (entry.is_regular_file(ec)) {
            ++count;
        }
    }
    return count;
}

} // namespace

TEST_CASE("FileBackend: small files are leased and deleted only on ack or reject", "[backend][file]")
{
    TempDirGuard guard("proxy_test_file_lease_ack");
    auto pool = std::make_shared<Common::Memory::BufferPool>();
    Proxy::Backend::File::FileOutputChannel output("out", guard.dir);
    Proxy::Backend::File::FileInputChannel input("in", guard.dir, pool);

    const std::string msg = "hello-file-lease";
    const Common::Compat::span<const std::byte> msgSpan(
        reinterpret_cast<const std::byte*>(msg.data()), msg.size());
    REQUIRE(output.send(msgSpan));
    REQUIRE(countRegularFiles(guard.dir) == 1);

    std::array<Backend::IngressFrame, 4> frames;
    auto res = input.receiveBatch(frames, std::chrono::milliseconds(50));
    REQUIRE(res.isOk());
    REQUIRE(res.unwrap() == 1);
    REQUIRE(frames[0].size() == msg.size());
    REQUIRE(std::string(reinterpret_cast<const char*>(frames[0].payload().data()), frames[0].size()) == msg);

    // File must remain on disk until settled with Ack/Reject.
    REQUIRE(countRegularFiles(guard.dir) == 1);

    // A second poll while in-flight must not duplicate the leased file.
    std::array<Backend::IngressFrame, 4> dupFrames;
    auto dupRes = input.receiveBatch(dupFrames, std::chrono::milliseconds(30));
    REQUIRE_FALSE(dupRes.isOk());

    frames[0].ack();
    REQUIRE(countRegularFiles(guard.dir) == 0);
}

TEST_CASE("FileBackend: unsettled release preserves file for redelivery", "[backend][file]")
{
    TempDirGuard guard("proxy_test_file_lease_release");
    auto pool = std::make_shared<Common::Memory::BufferPool>();
    Proxy::Backend::File::FileOutputChannel output("out", guard.dir);
    Proxy::Backend::File::FileInputChannel input("in", guard.dir, pool);

    const std::string msg = "retry-me";
    REQUIRE(output.send(Common::Compat::span<const std::byte>(
        reinterpret_cast<const std::byte*>(msg.data()), msg.size())));

    {
        std::array<Backend::IngressFrame, 2> frames;
        auto res = input.receiveBatch(frames, std::chrono::milliseconds(50));
        REQUIRE(res.isOk());
        REQUIRE(res.unwrap() == 1);
        // Destroyed without ack -> settles with Settlement::Release
    }

    // File must still exist on disk and be redelivered.
    REQUIRE(countRegularFiles(guard.dir) == 1);

    std::array<Backend::IngressFrame, 2> retryFrames;
    auto retryRes = input.receiveBatch(retryFrames, std::chrono::milliseconds(50));
    REQUIRE(retryRes.isOk());
    REQUIRE(retryRes.unwrap() == 1);
    REQUIRE(retryFrames[0].size() == msg.size());
    retryFrames[0].reject();
    REQUIRE(countRegularFiles(guard.dir) == 0);
}

TEST_CASE("FileBackend: oversized files (> BufferPool block) are mapped via MappedFile", "[backend][file]")
{
    TempDirGuard guard("proxy_test_file_oversized");
    auto pool = std::make_shared<Common::Memory::BufferPool>();
    Proxy::Backend::File::FileOutputChannel output("out", guard.dir);
    Proxy::Backend::File::FileInputChannel input("in", guard.dir, pool);

    constexpr std::size_t kLargeSize = Common::Memory::BufferPool::DefaultBlockSize + 128 * 1024;
    std::vector<std::byte> largePayload(kLargeSize);
    for (std::size_t i = 0; i < kLargeSize; ++i) {
        largePayload[i] = static_cast<std::byte>(i & 0xFF);
    }

    REQUIRE(output.send(Common::Compat::span<const std::byte>(largePayload.data(), largePayload.size())));
    REQUIRE(countRegularFiles(guard.dir) == 1);

    std::array<Backend::IngressFrame, 4> frames;
    auto res = input.receiveBatch(frames, std::chrono::milliseconds(50));
    REQUIRE(res.isOk());
    REQUIRE(res.unwrap() == 1);
    REQUIRE(frames[0].size() == kLargeSize);

    const auto receivedSpan = frames[0].payload();
    REQUIRE(std::equal(largePayload.begin(), largePayload.end(), receivedSpan.begin(), receivedSpan.end()));
    REQUIRE(countRegularFiles(guard.dir) == 1);

    frames[0].ack();
    REQUIRE(countRegularFiles(guard.dir) == 0);
}

TEST_CASE("FileBackend: mixed batch of small, oversized, and empty files", "[backend][file]")
{
    TempDirGuard guard("proxy_test_file_mixed");
    auto pool = std::make_shared<Common::Memory::BufferPool>();
    Proxy::Backend::File::FileOutputChannel output("out", guard.dir);
    Proxy::Backend::File::FileInputChannel input("in", guard.dir, pool);

    const std::vector<std::byte> smallData(128, std::byte { 0x42 });
    const std::vector<std::byte> largeData(Common::Memory::BufferPool::DefaultBlockSize + 4096, std::byte { 0x7A });
    const std::vector<std::byte> emptyData;

    REQUIRE(output.send(smallData));
    REQUIRE(output.send(largeData));
    REQUIRE(output.send(emptyData));
    REQUIRE(countRegularFiles(guard.dir) == 3);

    std::array<Backend::IngressFrame, 8> frames;
    auto res = input.receiveBatch(frames, std::chrono::milliseconds(50));
    REQUIRE(res.isOk());
    REQUIRE(res.unwrap() == 3);

    std::size_t totalBytes = 0;
    for (std::size_t i = 0; i < res.unwrap(); ++i) {
        totalBytes += frames[i].size();
        frames[i].ack();
    }
    REQUIRE(totalBytes == smallData.size() + largeData.size());
    REQUIRE(countRegularFiles(guard.dir) == 0);
}

TEST_CASE("FileBackend: frame survives FileInputChannel destruction and ignores dotfiles", "[backend][file]")
{
    TempDirGuard guard("proxy_test_file_lifetime_and_dotfiles");
    Proxy::Backend::File::FileOutputChannel output("out", guard.dir);

    // Create a hidden dotfile that must be ignored by polling.
    {
        std::ofstream hidden(guard.dir / ".tmp_in_progress.dat", std::ios::binary);
        hidden << "partial";
    }

    const std::string msg = "outlives-channel";
    REQUIRE(output.send(Common::Compat::span<const std::byte>(
        reinterpret_cast<const std::byte*>(msg.data()), msg.size())));

    std::array<Backend::IngressFrame, 4> frames;
    {
        // Channel owns its own private BufferPool (nullptr passed); destroy channel before settling.
        Proxy::Backend::File::FileInputChannel input("in", guard.dir, nullptr);
        auto res = input.receiveBatch(frames, std::chrono::milliseconds(50));
        REQUIRE(res.isOk());
        REQUIRE(res.unwrap() == 1);
    }

    // Payload and settlement must remain valid after FileInputChannel is destroyed.
    REQUIRE(frames[0].size() == msg.size());
    REQUIRE(std::string(reinterpret_cast<const char*>(frames[0].payload().data()), frames[0].size()) == msg);
    frames[0].ack();

    // Only the hidden dotfile should remain.
    REQUIRE(countRegularFiles(guard.dir) == 1);
    REQUIRE(std::filesystem::exists(guard.dir / ".tmp_in_progress.dat"));
}

TEST_CASE("FileBackend: batch mode packs sendBatch into one segment and buffers overflow frames", "[backend][file]")
{
    TempDirGuard guard("proxy_test_file_batch_basic");
    auto pool = std::make_shared<Common::Memory::BufferPool>();
    Proxy::Backend::File::FileOutputChannel output("out", guard.dir, Proxy::Backend::File::FileTransportMode::Batch);
    Proxy::Backend::File::FileInputChannel input("in", guard.dir, pool, Proxy::Backend::File::FileTransportMode::Batch);

    const std::array<std::string, 5> msgs = { "m0", "m1-longer", "", "m3-payload", "m4" };
    std::array<Common::Compat::span<const std::byte>, 5> spans;
    for (std::size_t i = 0; i < msgs.size(); ++i) {
        spans[i] = Common::Compat::span<const std::byte>(
            reinterpret_cast<const std::byte*>(msgs[i].data()), msgs[i].size());
    }

    REQUIRE(output.sendBatch(spans) == 5);
    REQUIRE(countRegularFiles(guard.dir) == 1);

    // Receive in two smaller batches (3 + 2) to exercise m_bufferedFrames.
    std::array<Backend::IngressFrame, 3> firstBatch;
    auto res1 = input.receiveBatch(firstBatch, std::chrono::milliseconds(50));
    REQUIRE(res1.isOk());
    REQUIRE(res1.unwrap() == 3);

    std::array<Backend::IngressFrame, 3> secondBatch;
    auto res2 = input.receiveBatch(secondBatch, std::chrono::milliseconds(50));
    REQUIRE(res2.isOk());
    REQUIRE(res2.unwrap() == 2);

    // Segment must remain on disk until all 5 frames settle.
    REQUIRE(countRegularFiles(guard.dir) == 1);

    for (std::size_t i = 0; i < 3; ++i) {
        REQUIRE(std::string(reinterpret_cast<const char*>(firstBatch[i].payload().data()), firstBatch[i].size()) == msgs[i]);
        firstBatch[i].ack();
    }
    REQUIRE(countRegularFiles(guard.dir) == 1);

    for (std::size_t i = 0; i < 2; ++i) {
        REQUIRE(std::string(reinterpret_cast<const char*>(secondBatch[i].payload().data()), secondBatch[i].size()) == msgs[3 + i]);
        secondBatch[i].ack();
    }
    REQUIRE(countRegularFiles(guard.dir) == 0);
}

TEST_CASE("FileBackend: batch mode partial release redelivers only the unsettled frame", "[backend][file]")
{
    TempDirGuard guard("proxy_test_file_batch_partial_release");
    auto pool = std::make_shared<Common::Memory::BufferPool>();
    Proxy::Backend::File::FileOutputChannel output("out", guard.dir, Proxy::Backend::File::FileTransportMode::Batch);
    Proxy::Backend::File::FileInputChannel input("in", guard.dir, pool, Proxy::Backend::File::FileTransportMode::Batch);

    const std::array<std::string, 3> msgs = { "keep-0", "retry-1", "keep-2" };
    std::array<Common::Compat::span<const std::byte>, 3> spans;
    for (std::size_t i = 0; i < msgs.size(); ++i) {
        spans[i] = Common::Compat::span<const std::byte>(
            reinterpret_cast<const std::byte*>(msgs[i].data()), msgs[i].size());
    }
    REQUIRE(output.sendBatch(spans) == 3);

    {
        std::array<Backend::IngressFrame, 4> frames;
        auto res = input.receiveBatch(frames, std::chrono::milliseconds(50));
        REQUIRE(res.isOk());
        REQUIRE(res.unwrap() == 3);
        frames[0].ack();
        // frames[1] intentionally left unsettled -> Settlement::Release
        frames[2].ack();
    }

    // Only the single re-emitted retry segment should remain on disk.
    REQUIRE(countRegularFiles(guard.dir) == 1);

    std::array<Backend::IngressFrame, 4> retryFrames;
    auto retryRes = input.receiveBatch(retryFrames, std::chrono::milliseconds(50));
    REQUIRE(retryRes.isOk());
    REQUIRE(retryRes.unwrap() == 1);
    REQUIRE(std::string(reinterpret_cast<const char*>(retryFrames[0].payload().data()), retryFrames[0].size()) == "retry-1");
    retryFrames[0].ack();
    REQUIRE(countRegularFiles(guard.dir) == 0);
}

TEST_CASE("FileBackend: batch mode rejects non-PXSG raw files loudly", "[backend][file]")
{
    TempDirGuard guard("proxy_test_file_batch_mismatch");
    auto pool = std::make_shared<Common::Memory::BufferPool>();
    Proxy::Backend::File::FileOutputChannel rawOutput("out", guard.dir, Proxy::Backend::File::FileTransportMode::File);
    Proxy::Backend::File::FileInputChannel batchInput("in", guard.dir, pool, Proxy::Backend::File::FileTransportMode::Batch);

    const std::string rawMsg = "plain-raw-payload";
    REQUIRE(rawOutput.send(Common::Compat::span<const std::byte>(
        reinterpret_cast<const std::byte*>(rawMsg.data()), rawMsg.size())));

    std::array<Backend::IngressFrame, 4> frames;
    auto res = batchInput.receiveBatch(frames, std::chrono::milliseconds(50));
    REQUIRE_FALSE(res.isOk());
}

TEST_CASE("FileBackend: batch mode oversized segment maps via MappedFile", "[backend][file]")
{
    TempDirGuard guard("proxy_test_file_batch_oversized");
    auto pool = std::make_shared<Common::Memory::BufferPool>();
    Proxy::Backend::File::FileOutputChannel output("out", guard.dir, Proxy::Backend::File::FileTransportMode::Batch);
    Proxy::Backend::File::FileInputChannel input("in", guard.dir, pool, Proxy::Backend::File::FileTransportMode::Batch);

    constexpr std::size_t kChunk = (Common::Memory::BufferPool::DefaultBlockSize / 2) + 8192;
    const std::vector<std::byte> partA(kChunk, std::byte { 0x11 });
    const std::vector<std::byte> partB(kChunk, std::byte { 0x22 });
    const std::array<Common::Compat::span<const std::byte>, 2> spans = {
        Common::Compat::span<const std::byte>(partA.data(), partA.size()),
        Common::Compat::span<const std::byte>(partB.data(), partB.size())
    };

    REQUIRE(output.sendBatch(spans) == 2);
    REQUIRE(countRegularFiles(guard.dir) == 1);

    std::array<Backend::IngressFrame, 4> frames;
    auto res = input.receiveBatch(frames, std::chrono::milliseconds(50));
    REQUIRE(res.isOk());
    REQUIRE(res.unwrap() == 2);
    REQUIRE(frames[0].size() == kChunk);
    REQUIRE(frames[1].size() == kChunk);
    REQUIRE(std::equal(partA.begin(), partA.end(), frames[0].payload().begin(), frames[0].payload().end()));
    REQUIRE(std::equal(partB.begin(), partB.end(), frames[1].payload().begin(), frames[1].payload().end()));
    frames[0].ack();
    frames[1].ack();
    REQUIRE(countRegularFiles(guard.dir) == 0);
}

TEST_CASE("FileBackend: performance benchmark", "[.benchmark][file]")
{
    using Clock = std::chrono::steady_clock;

    // 1. Burst send + batch receive + ack throughput
    {
        TempDirGuard guard("proxy_bench_file_burst");
        auto pool = std::make_shared<Common::Memory::BufferPool>();
        Proxy::Backend::File::FileOutputChannel output("out", guard.dir);
        Proxy::Backend::File::FileInputChannel input("in", guard.dir, pool);

        constexpr std::size_t kCount = 500;
        const std::vector<std::byte> payload(1024, std::byte { 0x5A });
        const Common::Compat::span<const std::byte> payloadSpan(payload.data(), payload.size());

        const auto sendStart = Clock::now();
        for (std::size_t i = 0; i < kCount; ++i) {
            REQUIRE(output.send(payloadSpan));
        }
        const auto sendEnd = Clock::now();

        std::array<Backend::IngressFrame, 64> frames;
        std::size_t receivedTotal = 0;
        const auto recvStart = Clock::now();
        while (receivedTotal < kCount) {
            auto res = input.receiveBatch(frames, std::chrono::milliseconds(100));
            REQUIRE(res.isOk());
            const std::size_t n = res.unwrap();
            for (std::size_t i = 0; i < n; ++i) {
                frames[i].ack();
            }
            receivedTotal += n;
        }
        const auto recvEnd = Clock::now();

        const double sendMs = std::chrono::duration<double, std::milli>(sendEnd - sendStart).count();
        const double recvMs = std::chrono::duration<double, std::milli>(recvEnd - recvStart).count();
        const double totalMs = std::chrono::duration<double, std::milli>(recvEnd - sendStart).count();
        std::cout << "[BENCH] Burst (" << kCount << " x 1KB): "
                  << "send=" << sendMs << "ms (" << (kCount / (sendMs / 1000.0)) << " msg/s), "
                  << "recv+ack=" << recvMs << "ms (" << (kCount / (recvMs / 1000.0)) << " msg/s), "
                  << "total=" << totalMs << "ms\n";
    }

    // 1b. Batch mode burst sendBatch + receiveBatch + ack throughput
    {
        TempDirGuard guard("proxy_bench_file_batch_burst");
        auto pool = std::make_shared<Common::Memory::BufferPool>();
        Proxy::Backend::File::FileOutputChannel output("out", guard.dir, Proxy::Backend::File::FileTransportMode::Batch);
        Proxy::Backend::File::FileInputChannel input("in", guard.dir, pool, Proxy::Backend::File::FileTransportMode::Batch);

        constexpr std::size_t kCount = 500;
        constexpr std::size_t kBatch = 64;
        const std::vector<std::byte> payload(1024, std::byte { 0x5A });
        const Common::Compat::span<const std::byte> payloadSpan(payload.data(), payload.size());
        std::array<Common::Compat::span<const std::byte>, kBatch> batchSpans;
        batchSpans.fill(payloadSpan);

        const auto sendStart = Clock::now();
        std::size_t sentTotal = 0;
        while (sentTotal < kCount) {
            const std::size_t chunk = std::min(kBatch, kCount - sentTotal);
            REQUIRE(output.sendBatch(Common::Compat::span<const Common::Compat::span<const std::byte>>(batchSpans.data(), chunk)) == chunk);
            sentTotal += chunk;
        }
        const auto sendEnd = Clock::now();

        std::array<Backend::IngressFrame, kBatch> frames;
        std::size_t receivedTotal = 0;
        const auto recvStart = Clock::now();
        while (receivedTotal < kCount) {
            auto res = input.receiveBatch(frames, std::chrono::milliseconds(100));
            REQUIRE(res.isOk());
            const std::size_t n = res.unwrap();
            for (std::size_t i = 0; i < n; ++i) {
                frames[i].ack();
            }
            receivedTotal += n;
        }
        const auto recvEnd = Clock::now();

        const double sendMs = std::chrono::duration<double, std::milli>(sendEnd - sendStart).count();
        const double recvMs = std::chrono::duration<double, std::milli>(recvEnd - recvStart).count();
        const double totalMs = std::chrono::duration<double, std::milli>(recvEnd - sendStart).count();
        std::cout << "[BENCH] Batch mode (" << kCount << " x 1KB, batch=" << kBatch << "): "
                  << "send=" << sendMs << "ms (" << (kCount / (sendMs / 1000.0)) << " msg/s), "
                  << "recv+ack=" << recvMs << "ms (" << (kCount / (recvMs / 1000.0)) << " msg/s), "
                  << "total=" << totalMs << "ms\n";
    }

    // 2. Idle wakeup latency (consumer blocked in receiveBatch when producer publishes)
    {
        TempDirGuard guard("proxy_bench_file_wakeup");
        auto pool = std::make_shared<Common::Memory::BufferPool>();
        Proxy::Backend::File::FileOutputChannel output("out", guard.dir);
        Proxy::Backend::File::FileInputChannel input("in", guard.dir, pool);

        constexpr std::size_t kIters = 40;
        const std::vector<std::byte> payload(256, std::byte { 0x3C });
        const Common::Compat::span<const std::byte> payloadSpan(payload.data(), payload.size());

        std::vector<double> latenciesUs;
        latenciesUs.reserve(kIters);

        for (std::size_t i = 0; i < kIters; ++i) {
            std::atomic<bool> ready { false };
            Clock::time_point sentAt { };
            std::thread producer([&]() {
                while (!ready.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                sentAt = Clock::now();
                (void)output.send(payloadSpan);
            });

            std::array<Backend::IngressFrame, 8> frames;
            ready.store(true, std::memory_order_release);
            auto res = input.receiveBatch(frames, std::chrono::milliseconds(500));
            const auto recvAt = Clock::now();
            producer.join();

            REQUIRE(res.isOk());
            REQUIRE(res.unwrap() == 1);
            frames[0].ack();

            latenciesUs.push_back(std::chrono::duration<double, std::micro>(recvAt - sentAt).count());
        }

        std::sort(latenciesUs.begin(), latenciesUs.end());
        const double avgUs = std::accumulate(latenciesUs.begin(), latenciesUs.end(), 0.0) / static_cast<double>(latenciesUs.size());
        const double p50Us = latenciesUs[latenciesUs.size() / 2];
        const double p95Us = latenciesUs[(latenciesUs.size() * 95) / 100];
        std::cout << "[BENCH] Wakeup latency (" << kIters << " iters): "
                  << "avg=" << avgUs << "us, p50=" << p50Us << "us, p95=" << p95Us << "us\n";
    }
}

TEST_CASE("FileBackend Log mode: append, roll segments, ack, and reclaim", "[backend][file][log]")
{
    TempDirGuard guard("proxy_test_file_log_roll");
    auto pool = std::make_shared<Common::Memory::BufferPool>();

    Proxy::Backend::File::FileLogOptions writerOpts;
    writerOpts.maxSegmentBytes = 96; // Force frequent rolling across small messages.
    Proxy::Backend::File::FileOutputChannel output(
        "out", guard.dir, Proxy::Backend::File::FileTransportMode::Log, writerOpts);

    Proxy::Backend::File::FileLogOptions readerOpts;
    readerOpts.consumerId = "consumer_a";
    Proxy::Backend::File::FileInputChannel input(
        "in", guard.dir, pool, Proxy::Backend::File::FileTransportMode::Log, readerOpts);

    constexpr std::size_t kTotal = 12;
    for (std::size_t i = 0; i < kTotal; ++i) {
        const std::string payload = "log-msg-" + std::to_string(i) + "-padding-bytes";
        REQUIRE(output.send(Common::Compat::span<const std::byte>(
            reinterpret_cast<const std::byte*>(payload.data()), payload.size())));
    }

    // Multiple rolled segments should exist before consumption.
    REQUIRE(countRegularFiles(guard.dir) >= 2);

    std::vector<std::string> received;
    std::array<Backend::IngressFrame, 4> frames;
    while (received.size() < kTotal) {
        auto res = input.receiveBatch(frames, std::chrono::milliseconds(100));
        REQUIRE(res.isOk());
        const std::size_t n = res.unwrap();
        for (std::size_t i = 0; i < n; ++i) {
            received.emplace_back(
                reinterpret_cast<const char*>(frames[i].payload().data()), frames[i].size());
            frames[i].ack();
        }
    }

    REQUIRE(received.size() == kTotal);
    for (std::size_t i = 0; i < kTotal; ++i) {
        REQUIRE(received[i] == "log-msg-" + std::to_string(i) + "-padding-bytes");
    }

    // Trigger one more poll so reader sees the trailing seal marker if the last segment was sealed.
    auto tailRes = input.receiveBatch(frames, std::chrono::milliseconds(20));
    REQUIRE_FALSE(tailRes.isOk());

    // All sealed segments should have been reclaimed, leaving at most 1 active unsealed segment.
    REQUIRE(countRegularFiles(guard.dir) <= 1);
}

TEST_CASE("FileBackend Log mode: crash recovery resumes from persisted consumer cursor", "[backend][file][log]")
{
    TempDirGuard guard("proxy_test_file_log_recovery");
    auto pool = std::make_shared<Common::Memory::BufferPool>();

    Proxy::Backend::File::FileLogOptions writerOpts;
    writerOpts.maxSegmentBytes = 128;
    Proxy::Backend::File::FileOutputChannel output(
        "out", guard.dir, Proxy::Backend::File::FileTransportMode::Log, writerOpts);

    for (std::size_t i = 0; i < 6; ++i) {
        const std::string msg = "persist-" + std::to_string(i);
        REQUIRE(output.send(Common::Compat::span<const std::byte>(
            reinterpret_cast<const std::byte*>(msg.data()), msg.size())));
    }

    // First consumer session: read & ack only the first 3 messages, then "crash" (destroy channel).
    {
        Proxy::Backend::File::FileLogOptions readerOpts;
        readerOpts.consumerId = "worker_1";
        Proxy::Backend::File::FileInputChannel input(
            "in", guard.dir, pool, Proxy::Backend::File::FileTransportMode::Log, readerOpts);

        std::array<Backend::IngressFrame, 3> frames;
        auto res = input.receiveBatch(frames, std::chrono::milliseconds(100));
        REQUIRE(res.isOk());
        REQUIRE(res.unwrap() == 3);
        for (std::size_t i = 0; i < 3; ++i) {
            REQUIRE(std::string(reinterpret_cast<const char*>(frames[i].payload().data()), frames[i].size())
                == "persist-" + std::to_string(i));
            frames[i].ack();
        }
    }

    // Rebooted consumer with the same consumerId must resume at message 3 (no duplicates).
    {
        Proxy::Backend::File::FileLogOptions readerOpts;
        readerOpts.consumerId = "worker_1";
        Proxy::Backend::File::FileInputChannel input(
            "in", guard.dir, pool, Proxy::Backend::File::FileTransportMode::Log, readerOpts);

        std::vector<std::string> remaining;
        std::array<Backend::IngressFrame, 8> frames;
        while (remaining.size() < 3) {
            auto res = input.receiveBatch(frames, std::chrono::milliseconds(100));
            REQUIRE(res.isOk());
            for (std::size_t i = 0; i < res.unwrap(); ++i) {
                remaining.emplace_back(
                    reinterpret_cast<const char*>(frames[i].payload().data()), frames[i].size());
                frames[i].ack();
            }
        }
        REQUIRE(remaining == std::vector<std::string> { "persist-3", "persist-4", "persist-5" });
    }
}

TEST_CASE("FileBackend Log mode: unsettled release redelivers record", "[backend][file][log]")
{
    TempDirGuard guard("proxy_test_file_log_release");
    auto pool = std::make_shared<Common::Memory::BufferPool>();

    Proxy::Backend::File::FileOutputChannel output(
        "out", guard.dir, Proxy::Backend::File::FileTransportMode::Log);
    Proxy::Backend::File::FileInputChannel input(
        "in", guard.dir, pool, Proxy::Backend::File::FileTransportMode::Log);

    const std::string msg = "redeliver-log-record";
    REQUIRE(output.send(Common::Compat::span<const std::byte>(
        reinterpret_cast<const std::byte*>(msg.data()), msg.size())));

    {
        std::array<Backend::IngressFrame, 2> frames;
        auto res = input.receiveBatch(frames, std::chrono::milliseconds(100));
        REQUIRE(res.isOk());
        REQUIRE(res.unwrap() == 1);
        // Destroyed without ack -> settles with Release.
    }

    std::array<Backend::IngressFrame, 2> retryFrames;
    auto retryRes = input.receiveBatch(retryFrames, std::chrono::milliseconds(100));
    REQUIRE(retryRes.isOk());
    REQUIRE(retryRes.unwrap() == 1);
    REQUIRE(std::string(reinterpret_cast<const char*>(retryFrames[0].payload().data()), retryFrames[0].size()) == msg);
    retryFrames[0].ack();
}

TEST_CASE("FileBackend Log mode: multi-consumer reclamation waits for slowest consumer", "[backend][file][log]")
{
    TempDirGuard guard("proxy_test_file_log_multi_consumer");
    auto pool = std::make_shared<Common::Memory::BufferPool>();

    Proxy::Backend::File::FileLogOptions writerOpts;
    writerOpts.maxSegmentBytes = 64;
    Proxy::Backend::File::FileOutputChannel output(
        "out", guard.dir, Proxy::Backend::File::FileTransportMode::Log, writerOpts);

    Proxy::Backend::File::FileLogOptions optsA;
    optsA.consumerId = "fast_consumer";
    Proxy::Backend::File::FileInputChannel consumerA(
        "in_a", guard.dir, pool, Proxy::Backend::File::FileTransportMode::Log, optsA);

    Proxy::Backend::File::FileLogOptions optsB;
    optsB.consumerId = "slow_consumer";
    Proxy::Backend::File::FileInputChannel consumerB(
        "in_b", guard.dir, pool, Proxy::Backend::File::FileTransportMode::Log, optsB);

    // Write enough messages to span at least 2 segments.
    for (std::size_t i = 0; i < 6; ++i) {
        const std::string msg = "multi-msg-payload-" + std::to_string(i);
        REQUIRE(output.send(Common::Compat::span<const std::byte>(
            reinterpret_cast<const std::byte*>(msg.data()), msg.size())));
    }
    const std::size_t initialSegments = countRegularFiles(guard.dir);
    REQUIRE(initialSegments >= 2);

    // Slow consumer reads & acks just 1 message so its cursor is registered on segment 1.
    std::array<Backend::IngressFrame, 8> frames;
    {
        auto res = consumerB.receiveBatch(Common::Compat::span<Backend::IngressFrame>(frames.data(), 1),
            std::chrono::milliseconds(100));
        REQUIRE(res.isOk());
        REQUIRE(res.unwrap() == 1);
        frames[0].ack();
    }

    // Fast consumer drains all 6 messages across all segments.
    std::size_t fastCount = 0;
    while (fastCount < 6) {
        auto res = consumerA.receiveBatch(frames, std::chrono::milliseconds(100));
        REQUIRE(res.isOk());
        for (std::size_t i = 0; i < res.unwrap(); ++i) {
            frames[i].ack();
            ++fastCount;
        }
    }

    // Segment 1 must NOT be deleted yet because slow_consumer is still on segment 1.
    REQUIRE(countRegularFiles(guard.dir) == initialSegments);

    // Now slow_consumer catches up on the remaining 5 messages.
    std::size_t slowCount = 1;
    while (slowCount < 6) {
        auto res = consumerB.receiveBatch(frames, std::chrono::milliseconds(100));
        REQUIRE(res.isOk());
        for (std::size_t i = 0; i < res.unwrap(); ++i) {
            frames[i].ack();
            ++slowCount;
        }
    }
    (void)consumerB.receiveBatch(frames, std::chrono::milliseconds(20));

    // Once both consumers have moved past the sealed segments, older segments are reclaimed.
    REQUIRE(countRegularFiles(guard.dir) < initialSegments);
}

TEST_CASE("FileBackend Log mode: oversized record (> 256 KiB) uses zero-copy mmap", "[backend][file][log]")
{
    TempDirGuard guard("proxy_test_file_log_oversized_mmap");
    auto pool = std::make_shared<Common::Memory::BufferPool>();

    Proxy::Backend::File::FileLogOptions writerOpts;
    writerOpts.maxSegmentBytes = 128ULL * 1024ULL;
    Proxy::Backend::File::FileOutputChannel output(
        "out", guard.dir, Proxy::Backend::File::FileTransportMode::Log, writerOpts);

    Proxy::Backend::File::FileLogOptions readerOpts;
    readerOpts.consumerId = "mmap_reader";
    Proxy::Backend::File::FileInputChannel input(
        "in", guard.dir, pool, Proxy::Backend::File::FileTransportMode::Log, readerOpts);

    constexpr std::size_t kLargeSize = 512ULL * 1024ULL;
    std::vector<std::byte> payload(kLargeSize);
    for (std::size_t i = 0; i < kLargeSize; ++i) {
        payload[i] = static_cast<std::byte>((i * 31u + 7u) & 0xFFu);
    }

    REQUIRE(output.send(Common::Compat::span<const std::byte>(payload.data(), payload.size())));

    std::array<Backend::IngressFrame, 4> frames;
    auto res = input.receiveBatch(frames, std::chrono::milliseconds(100));
    REQUIRE(res.isOk());
    REQUIRE(res.unwrap() == 1);
    REQUIRE(frames[0].size() == kLargeSize);
    const auto leased = frames[0].backing().get<Backend::LeasedFrameBacking>();
    REQUIRE(leased.has_value());
    REQUIRE(leased->get().lease.describeBacking() == "file:log-mmap");
    REQUIRE(std::equal(payload.begin(), payload.end(), frames[0].payload().begin()));
    frames[0].ack();

    // Poll once to consume the trailing seal marker and reclaim the oversized segment.
    (void)input.receiveBatch(frames, std::chrono::milliseconds(20));
    REQUIRE(countRegularFiles(guard.dir) == 0);
}
