#include "core/net/framing/AutoFramingParser.hpp"
#include "core/net/framing/DelimiterFramingEncoder.hpp"
#include "core/net/framing/DelimiterFramingParser.hpp"
#include "core/net/framing/EnvelopeFramingEncoder.hpp"
#include "core/net/framing/EnvelopeFramingParser.hpp"
#include "core/net/framing/LengthFramingEncoder.hpp"
#include "core/net/framing/LengthFramingParser.hpp"
#include "core/net/framing/RawChunkFramingEncoder.hpp"
#include "core/net/framing/RawChunkFramingParser.hpp"
#include <catch2/catch_test_macros.hpp>
#include <string>

using namespace Core::Net::Framing;

TEST_CASE("LengthFramingParser & Encoder: Round-trip, fragmentation and coalescing", "[framing][length]")
{
    LengthFramingConfig config {
        .lengthBytes = 4,
        .endianness = Endianness::Big,
        .lengthIncludesPrefix = false,
        .maxFrameSize = 1024 * 1024
    };

    LengthFramingEncoder encoder(config);
    LengthFramingParser parser(config);

    std::string msg1 = "Hello World";
    std::string msg2 = "High Performance C++20 Gateway";

    auto wire1 = encoder.encode(Common::Compat::span<const std::byte>(
        reinterpret_cast<const std::byte*>(msg1.data()), msg1.size()));
    auto wire2 = encoder.encode(Common::Compat::span<const std::byte>(
        reinterpret_cast<const std::byte*>(msg2.data()), msg2.size()));

    SECTION("Coalesced multiple frames in single chunk")
    {
        std::vector<std::byte> combined = wire1;
        combined.insert(combined.end(), wire2.begin(), wire2.end());

        parser.pushChunk(combined);

        auto frame1 = parser.nextFrame();
        REQUIRE(frame1.has_value());
        REQUIRE(std::string(reinterpret_cast<const char*>(frame1->payload.data()), frame1->payload.size()) == msg1);
        REQUIRE(frame1->rawWireFrame == wire1);

        auto frame2 = parser.nextFrame();
        REQUIRE(frame2.has_value());
        REQUIRE(std::string(reinterpret_cast<const char*>(frame2->payload.data()), frame2->payload.size()) == msg2);
        REQUIRE(frame2->rawWireFrame == wire2);

        REQUIRE_FALSE(parser.nextFrame().has_value());
    }

    SECTION("Fragmented stream: 1 byte at a time")
    {
        for (std::size_t i = 0; i < wire1.size() - 1; ++i) {
            parser.pushChunk(Common::Compat::span<const std::byte>(&wire1[i], 1));
            REQUIRE_FALSE(parser.nextFrame().has_value());
        }

        parser.pushChunk(Common::Compat::span<const std::byte>(&wire1.back(), 1));
        auto frame = parser.nextFrame();
        REQUIRE(frame.has_value());
        REQUIRE(std::string(reinterpret_cast<const char*>(frame->payload.data()), frame->payload.size()) == msg1);
        REQUIRE(frame->rawWireFrame == wire1);
    }
}

TEST_CASE("DelimiterFramingParser & Encoder: Delimiter separation", "[framing][delimiter]")
{
    DelimiterFramingConfig config {
        .delimiter = "\r\n",
        .stripDelimiter = true
    };

    DelimiterFramingEncoder encoder(config);
    DelimiterFramingParser parser(config);

    std::string line = "GET /orders HTTP/1.1";
    auto wire = encoder.encode(Common::Compat::span<const std::byte>(
        reinterpret_cast<const std::byte*>(line.data()), line.size()));

    parser.pushChunk(wire);
    auto frame = parser.nextFrame();
    REQUIRE(frame.has_value());
    REQUIRE(std::string(reinterpret_cast<const char*>(frame->payload.data()), frame->payload.size()) == line);
    REQUIRE(frame->rawWireFrame == wire);
}

TEST_CASE("AutoFramingParser: Automatic sniffing across protocols", "[framing][auto]")
{
    SECTION("Auto-detect Native Proxy Envelope")
    {
        AutoFramingParser autoParser;
        EnvelopeFramingEncoder envEncoder;

        std::string payload = "Enveloped Proxy Message";
        auto wire = envEncoder.encode(Common::Compat::span<const std::byte>(
            reinterpret_cast<const std::byte*>(payload.data()), payload.size()));

        autoParser.pushChunk(wire);
        auto frame = autoParser.nextFrame();

        REQUIRE(autoParser.detectedMode() == DetectedFramingMode::Envelope);
        REQUIRE(frame.has_value());
        REQUIRE(std::string(reinterpret_cast<const char*>(frame->payload.data()), frame->payload.size()) == payload);
        REQUIRE(frame->rawWireFrame == wire);
    }

    SECTION("Auto-detect Line / Delimited Stream")
    {
        AutoFramingParser autoParser;
        std::string jsonLine = "{\"orderId\": 12345, \"amount\": 99.5}\n";

        autoParser.pushChunk(Common::Compat::span<const std::byte>(
            reinterpret_cast<const std::byte*>(jsonLine.data()), jsonLine.size()));
        auto frame = autoParser.nextFrame();

        REQUIRE(autoParser.detectedMode() == DetectedFramingMode::Delimiter);
        REQUIRE(frame.has_value());
        REQUIRE(std::string(reinterpret_cast<const char*>(frame->payload.data()), frame->payload.size()) == "{\"orderId\": 12345, \"amount\": 99.5}");
    }

    SECTION("Auto-detect Binary Length-Prefixed Stream")
    {
        AutoFramingParser autoParser;
        LengthFramingEncoder lenEncoder(LengthFramingConfig { .lengthBytes = 4, .endianness = Endianness::Big });

        std::string binData = "\x01\x02\x03\x04\x05";
        auto wire = lenEncoder.encode(Common::Compat::span<const std::byte>(
            reinterpret_cast<const std::byte*>(binData.data()), binData.size()));

        autoParser.pushChunk(wire);
        auto frame = autoParser.nextFrame();

        REQUIRE(autoParser.detectedMode() == DetectedFramingMode::LengthPrefixed);
        REQUIRE(frame.has_value());
        REQUIRE(frame->payload.size() == 5);
        REQUIRE(frame->rawWireFrame == wire);
    }
}
