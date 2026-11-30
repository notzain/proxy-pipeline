#include "common/memory/SmallSpanBuffer.hpp"
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

struct TrackedItem {
    static inline int constructed = 0;
    static inline int destroyed = 0;

    int value { 0 };
    std::string label;

    TrackedItem()
    {
        ++constructed;
    }

    TrackedItem(TrackedItem&& other) noexcept
        : value(other.value)
        , label(std::move(other.label))
    {
        ++constructed;
    }

    TrackedItem& operator=(TrackedItem&& other) noexcept
    {
        value = other.value;
        label = std::move(other.label);
        return *this;
    }

    TrackedItem(const TrackedItem&) = delete;
    TrackedItem& operator=(const TrackedItem&) = delete;

    ~TrackedItem()
    {
        ++destroyed;
    }
};

} // namespace

TEST_CASE("Common::Memory::SmallSpanBuffer inline stack capacity", "[memory][core]")
{
    Common::Memory::SmallSpanBuffer<int, 4> buffer(4);
    CHECK(buffer.capacity() == 4);

    for (int i = 0; i < 4; ++i) {
        buffer[i] = i * 10;
    }

    auto span = buffer.span(4);
    REQUIRE(span.size() == 4);
    CHECK(span[0] == 0);
    CHECK(span[1] == 10);
    CHECK(span[2] == 20);
    CHECK(span[3] == 30);
}

TEST_CASE("Common::Memory::SmallSpanBuffer heap spillover", "[memory][core]")
{
    Common::Memory::SmallSpanBuffer<int, 4> buffer(10);
    CHECK(buffer.capacity() == 10);

    for (int i = 0; i < 10; ++i) {
        buffer[i] = i * 5;
    }

    auto span = buffer.span(7);
    REQUIRE(span.size() == 7);
    CHECK(span[0] == 0);
    CHECK(span[6] == 30);
}

TEST_CASE("Common::Memory::SmallSpanBuffer move construction and assignment rebind inline storage safely", "[memory][core]")
{
    Common::Memory::SmallSpanBuffer<std::string, 4> moved(0);
    {
        Common::Memory::SmallSpanBuffer<std::string, 4> source(3);
        source[0] = "alpha";
        source[1] = "beta";
        source[2] = "gamma";
        const auto* sourcePtr = source.data();

        Common::Memory::SmallSpanBuffer<std::string, 4> constructed(std::move(source));
        CHECK(source.size() == 0);
        CHECK(source.data() == nullptr);
        CHECK(constructed.size() == 3);
        CHECK(constructed.data() != sourcePtr);
        CHECK(constructed[0] == "alpha");
        CHECK(constructed[1] == "beta");
        CHECK(constructed[2] == "gamma");

        moved = std::move(constructed);
        CHECK(constructed.size() == 0);
        CHECK(constructed.data() == nullptr);
    }

    // Source and intermediate objects are destroyed; moved must own valid inline data.
    REQUIRE(moved.size() == 3);
    CHECK(moved[0] == "alpha");
    CHECK(moved[1] == "beta");
    CHECK(moved[2] == "gamma");
}

TEST_CASE("Common::Memory::SmallSpanBuffer constructs only requested count and skips inline on heap spill", "[memory][core]")
{
    TrackedItem::constructed = 0;
    TrackedItem::destroyed = 0;
    {
        Common::Memory::SmallSpanBuffer<TrackedItem, 8> inlineBuf(3);
        CHECK(TrackedItem::constructed == 3);
        CHECK(TrackedItem::destroyed == 0);
        inlineBuf[0].value = 42;
        inlineBuf[0].label = "inline";

        auto moved = std::move(inlineBuf);
        CHECK(moved.size() == 3);
        CHECK(moved[0].value == 42);
        CHECK(moved[0].label == "inline");
    }
    CHECK(TrackedItem::constructed == TrackedItem::destroyed);

    TrackedItem::constructed = 0;
    TrackedItem::destroyed = 0;
    {
        // Spills directly to heap: should construct exactly 10 elements, not 10 + 8 inline.
        Common::Memory::SmallSpanBuffer<TrackedItem, 8> heapBuf(10);
        CHECK(TrackedItem::constructed == 10);
        heapBuf[9].value = 99;

        auto moved = std::move(heapBuf);
        CHECK(moved.size() == 10);
        CHECK(moved[9].value == 99);
        CHECK(heapBuf.size() == 0);
    }
    CHECK(TrackedItem::constructed == TrackedItem::destroyed);
}
