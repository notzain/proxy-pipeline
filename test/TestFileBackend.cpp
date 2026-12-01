#include "backend/file/FileInputChannel.hpp"
#include "backend/file/FileOutputChannel.hpp"
#include "backend/message/IngressFrame.hpp"
#include "common/memory/BufferPool.hpp"
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <memory>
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
