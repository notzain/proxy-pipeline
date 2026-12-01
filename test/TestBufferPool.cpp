#include "common/compat/Jthread.hpp"
#include "common/memory/BufferPool.hpp"
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <memory>
#include <set>
#include <thread>
#include <vector>

TEST_CASE("Common::Memory::BufferPool allocation and release", "[memory]")
{
    Common::Memory::BufferPool pool(1024, 4);

    CHECK(pool.available() == 4);

    auto b1 = pool.acquireBlock();
    auto b2 = pool.acquireBlock();
    auto b3 = pool.acquireBlock();
    auto b4 = pool.acquireBlock();

    REQUIRE(b1.has_value());
    REQUIRE(b2.has_value());
    REQUIRE(b3.has_value());
    REQUIRE(b4.has_value());

    CHECK(pool.available() == 0);
    CHECK_FALSE(pool.acquireBlock().has_value()); // Exhausted

    pool.release(b1->blockIndex);
    CHECK(pool.available() == 1);

    auto b5 = pool.acquireBlock();
    REQUIRE(b5.has_value());
    CHECK(pool.available() == 0);

    pool.release(b2->blockIndex);
    pool.release(b3->blockIndex);
    pool.release(b4->blockIndex);
    pool.release(b5->blockIndex);
    CHECK(pool.available() == 4);
}

TEST_CASE("Common::Memory::BufferPool multi-threaded concurrent churn", "[memory]")
{
    constexpr std::size_t Threads = 4;
    constexpr std::size_t Iterations = 5000;
    auto pool = std::make_shared<Common::Memory::BufferPool>(256, 16);

    std::vector<Common::Compat::jthread> workers;
    for (std::size_t t = 0; t < Threads; ++t) {
        workers.emplace_back([pool]() {
            for (std::size_t i = 0; i < Iterations; ++i) {
                auto block = pool->acquireBlock();
                if (block) {
                    block->writable[0] = static_cast<std::byte>(i & 0xFF);
                    pool->release(block->blockIndex);
                } else {
                    std::this_thread::yield();
                }
            }
        });
    }

    workers.clear();
    CHECK(pool->available() == 16);
}

TEST_CASE("Common::Memory::BufferPool batch acquire and release", "[memory]")
{
    Common::Memory::BufferPool pool(512, 10);
    std::array<Common::Memory::BufferPool::ClaimedBlock, 16> blocks { };

    const std::size_t got1 = pool.acquireBlocks(Common::Compat::span<Common::Memory::BufferPool::ClaimedBlock>(blocks.data(), 6));
    REQUIRE(got1 == 6);
    CHECK(pool.available() == 4);

    // Requesting more than remaining returns only what is left (4)
    const std::size_t got2 = pool.acquireBlocks(Common::Compat::span<Common::Memory::BufferPool::ClaimedBlock>(blocks.data() + 6, 8));
    REQUIRE(got2 == 4);
    CHECK(pool.available() == 0);

    // Every acquired block index must be unique and within [0, 10)
    std::set<std::uint32_t> uniqueIndices;
    std::array<std::uint32_t, 10> indices { };
    for (std::size_t i = 0; i < 10; ++i) {
        CHECK(blocks[i].writable.size() == 512);
        uniqueIndices.insert(blocks[i].blockIndex);
        indices[i] = blocks[i].blockIndex;
    }
    CHECK(uniqueIndices.size() == 10);

    pool.releaseBatch(Common::Compat::span<const std::uint32_t>(indices.data(), 10));
    CHECK(pool.available() == 10);

    // Concurrent multi-threaded batch churn must never lose or duplicate blocks
    auto sharedPool = std::make_shared<Common::Memory::BufferPool>(256, 64);
    std::vector<Common::Compat::jthread> workers;
    std::atomic<std::size_t> totalAcquired { 0 };
    for (std::size_t t = 0; t < 4; ++t) {
        workers.emplace_back([sharedPool, &totalAcquired]() {
            std::array<Common::Memory::BufferPool::ClaimedBlock, 8> localBlocks { };
            std::array<std::uint32_t, 8> localIndices { };
            for (std::size_t iter = 0; iter < 2500; ++iter) {
                const std::size_t n = sharedPool->acquireBlocks(
                    Common::Compat::span<Common::Memory::BufferPool::ClaimedBlock>(localBlocks.data(), localBlocks.size()));
                if (n > 0) {
                    totalAcquired.fetch_add(n, std::memory_order_relaxed);
                    for (std::size_t k = 0; k < n; ++k) {
                        localBlocks[k].writable[0] = static_cast<std::byte>(k);
                        localIndices[k] = localBlocks[k].blockIndex;
                    }
                    sharedPool->releaseBatch(Common::Compat::span<const std::uint32_t>(localIndices.data(), n));
                } else {
                    std::this_thread::yield();
                }
            }
        });
    }
    workers.clear();
    CHECK(totalAcquired.load() > 0);
    CHECK(sharedPool->available() == 64);
}
