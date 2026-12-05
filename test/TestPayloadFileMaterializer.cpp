#include "backend/message/MessageView.hpp"
#include "core/io/FileType.hpp"
#include "core/io/PayloadFile.hpp"
#include "core/io/PayloadFileMaterializer.hpp"
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace {

struct StagingDirGuard {
    std::filesystem::path dir;

    explicit StagingDirGuard(const char* name)
        : dir(std::filesystem::temp_directory_path() / name)
    {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
    }

    ~StagingDirGuard()
    {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

std::vector<std::byte> bytesFrom(std::initializer_list<std::uint8_t> values)
{
    std::vector<std::byte> out;
    out.reserve(values.size());
    for (const std::uint8_t v : values) {
        out.push_back(static_cast<std::byte>(v));
    }
    return out;
}

std::string readFileText(const std::filesystem::path& path)
{
    std::ifstream ifs(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
}

inline constexpr Core::Io::FileType CustomTelemetryArchive {
    "telemetry_archive",
    ".tarc",
    &Core::Io::matchMagic<0, 'T', 'A', 'R', 'C'>
};

bool matchCustomZipBundle(Common::Compat::span<const std::byte> data) noexcept
{
    return Core::Io::FileTypes::Zip.matches(data)
        && data.size() >= 8
        && data[4] == std::byte { 'C' }
    && data[5] == std::byte { 'S' }
    && data[6] == std::byte { 'T' }
    && data[7] == std::byte { 'M' };
}

inline constexpr Core::Io::FileType CustomZipBundle {
    "custom_zip_bundle",
    ".mybundle",
    &matchCustomZipBundle
};

} // namespace

TEST_CASE("FileType: built-in magic detection and custom extensible descriptors", "[core][io][filetype]")
{
    const auto png = bytesFrom({ 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0x00 });
    const auto zip = bytesFrom({ 'P', 'K', 0x03, 0x04, 0x14, 0x00 });
    const auto elf = bytesFrom({ 0x7F, 'E', 'L', 'F', 0x02, 0x01 });
    const auto pdf = bytesFrom({ '%', 'P', 'D', 'F', '-', '1', '.', '7' });
    const auto unknown = bytesFrom({ 'H', 'e', 'l', 'l', 'o' });

    REQUIRE(Core::Io::FileTypes::Png.matches(png));
    REQUIRE_FALSE(Core::Io::FileTypes::Zip.matches(png));

    REQUIRE(Core::Io::detectFileType(png) == Core::Io::FileTypes::Png);
    REQUIRE(Core::Io::detectFileType(zip) == Core::Io::FileTypes::Zip);
    REQUIRE(Core::Io::detectFileType(elf) == Core::Io::FileTypes::Elf);
    REQUIRE(Core::Io::detectFileType(pdf) == Core::Io::FileTypes::Pdf);
    REQUIRE(Core::Io::detectFileType(unknown) == Core::Io::FileTypes::Unknown);
    REQUIRE(Core::Io::detectFileType(unknown).isUnknown());

    // Custom format via matchMagic + custom container sub-format ordered before generic Zip.
    const auto tarc = bytesFrom({ 'T', 'A', 'R', 'C', 0x01, 0x02 });
    const auto bundle = bytesFrom({ 'P', 'K', 0x03, 0x04, 'C', 'S', 'T', 'M', 0x00 });

    constexpr std::array<Core::Io::FileType, 4> kCustomCandidates {
        CustomZipBundle,
        CustomTelemetryArchive,
        Core::Io::FileTypes::Png,
        Core::Io::FileTypes::Zip,
    };

    REQUIRE(CustomTelemetryArchive.matches(tarc));
    REQUIRE(Core::Io::detectFileType(tarc, kCustomCandidates) == CustomTelemetryArchive);
    REQUIRE(Core::Io::detectFileType(bundle, kCustomCandidates) == CustomZipBundle);
    REQUIRE(Core::Io::detectFileType(zip, kCustomCandidates) == Core::Io::FileTypes::Zip);
}

TEST_CASE("PayloadFileMaterializer: stages MessageView payload with RAII cleanup", "[core][io][materializer]")
{
    StagingDirGuard guard("proxy_test_materializer_basic");
    Core::Io::PayloadFileMaterializer materializer(guard.dir);

    const std::string payloadStr = "\x89PNG\r\n\x1a\nfake-png-body";
    const Backend::MessageView msg(Common::Compat::span<const std::byte>(
        reinterpret_cast<const std::byte*>(payloadStr.data()), payloadStr.size()));

    std::filesystem::path stagedPath;
    {
        auto res = materializer.materialize(msg, { .autoDetectExtension = true });
        REQUIRE(res.isOk());
        auto file = std::move(res).unwrap();
        REQUIRE(file.valid());
        REQUIRE(file.size() == payloadStr.size());
        stagedPath = file.path();

        REQUIRE(stagedPath.parent_path() == guard.dir);
        REQUIRE(stagedPath.extension() == ".png");
        REQUIRE(std::filesystem::exists(stagedPath));
        REQUIRE(readFileText(stagedPath) == payloadStr);

        // Move semantics transfer ownership without premature unlink.
        Core::Io::PayloadFile moved = std::move(file);
        REQUIRE_FALSE(file.valid());
        REQUIRE(moved.valid());
        REQUIRE(std::filesystem::exists(stagedPath));
    }

    // Destroyed RAII handle unlinks the staged file automatically.
    REQUIRE_FALSE(std::filesystem::exists(stagedPath));
}

TEST_CASE("PayloadFileMaterializer: sanitizes extension hints against path traversal", "[core][io][materializer]")
{
    StagingDirGuard guard("proxy_test_materializer_sanitize");
    Core::Io::PayloadFileMaterializer materializer(guard.dir);

    const auto data = bytesFrom({ 0x01, 0x02, 0x03 });
    auto res = materializer.materialize(data, { .extensionHint = "../../evil.zip" });
    REQUIRE(res.isOk());
    auto file = std::move(res).unwrap();
    REQUIRE(file.path().parent_path() == guard.dir);
    REQUIRE(file.path().filename().string().find("..") == std::string::npos);
    REQUIRE(file.path().extension() == ".zip");
}

TEST_CASE("PayloadFileMaterializer: concurrent materialization across threads", "[core][io][materializer]")
{
    StagingDirGuard guard("proxy_test_materializer_concurrent");
    Core::Io::PayloadFileMaterializer materializer(guard.dir);

    constexpr int kThreads = 4;
    constexpr int kPerThread = 50;
    std::atomic<int> failures { 0 };
    std::vector<std::thread> workers;
    workers.reserve(kThreads);

    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            for (int i = 0; i < kPerThread; ++i) {
                const std::string body = "t" + std::to_string(t) + "_i" + std::to_string(i);
                auto res = materializer.materialize(
                    Common::Compat::span<const std::byte>(
                        reinterpret_cast<const std::byte*>(body.data()), body.size()),
                    { .extensionHint = ".bin" });
                if (!res.isOk()) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                auto file = std::move(res).unwrap();
                if (readFileText(file.path()) != body) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    for (auto& w : workers) {
        w.join();
    }
    REQUIRE(failures.load() == 0);

    // All staged files should be cleaned up after worker scopes exit.
    std::size_t remaining = 0;
    for (const auto& entry : std::filesystem::directory_iterator(guard.dir)) {
        if (entry.is_regular_file()) {
            ++remaining;
        }
    }
    REQUIRE(remaining == 0);
}
