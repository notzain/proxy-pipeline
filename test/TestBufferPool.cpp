#include "common/compat/Jthread.hpp"
#include "common/memory/BufferPool.hpp"
#include <catch2/catch_test_macros.hpp>
#include <memory>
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
