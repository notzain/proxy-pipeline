#include "backend/message/MessageView.hpp"
#include "core/net/TcpInputChannel.hpp"
#include "core/net/TcpMetadata.hpp"
#include "core/net/TcpOutputChannel.hpp"
#include "core/net/framing/LengthFramingEncoder.hpp"
#include "core/net/framing/LengthFramingParser.hpp"
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <thread>

using namespace Core::Net;
using namespace std::chrono_literals;

TEST_CASE("TcpInputChannel & TcpOutputChannel: End-to-end transmission", "[tcp][channel]")
{
    const std::uint16_t testPort = 19876;
    const std::string host = "127.0.0.1";

    auto parser = std::make_unique<Framing::LengthFramingParser>(Framing::LengthFramingConfig {
        .lengthBytes = 4,
        .endianness = Framing::Endianness::Big,
        .lengthIncludesPrefix = false });

    TcpInputChannel inChannel("tcp_in", host, testPort, std::move(parser));
    REQUIRE(inChannel.isListening());

    auto encoder = std::make_unique<Framing::LengthFramingEncoder>(Framing::LengthFramingConfig {
        .lengthBytes = 4,
        .endianness = Framing::Endianness::Big,
        .lengthIncludesPrefix = false });

    TcpOutputChannel outChannel("tcp_out", host, testPort, std::move(encoder));

    std::string testMsg = "Hello Transparent TCP Gateway!";
    auto msgBytes = Common::Compat::span<const std::byte>(
        reinterpret_cast<const std::byte*>(testMsg.data()), testMsg.size());

    // Send via outChannel
    bool sendOk = outChannel.send(msgBytes);
    REQUIRE(sendOk);

    // Receive via inChannel
    std::vector<std::byte> rxBuf(1024);
    Backend::BufferSlot slot;
    slot.buffer = Common::Compat::span<std::byte>(rxBuf.data(), rxBuf.size());

    auto res = inChannel.receiveSlot(slot, 500ms);
    REQUIRE(res.isOk());

    constexpr std::size_t preambleSize = sizeof(Backend::EnvelopeHeader) + sizeof(TcpMetadata);
    REQUIRE(slot.size == preambleSize + testMsg.size());

    // Verify MessageView correctly decodes envelope and metadata
    auto maybeMsg = Backend::MessageView::from(Common::Compat::span<const std::byte>(slot.buffer.data(), slot.size));
    REQUIRE(maybeMsg.has_value());
    REQUIRE(maybeMsg->protocol().value() == IPPROTO_TCP);
    REQUIRE(maybeMsg->metadata().size() == sizeof(TcpMetadata));
    REQUIRE(maybeMsg->payload().size() == testMsg.size());

    // Extract strongly-typed TcpMetadata and verify all fields
    auto maybeTcpMeta = maybeMsg->getMetadata<TcpMetadata>();
    REQUIRE(maybeTcpMeta.has_value());
    REQUIRE(maybeTcpMeta->addressFamily == 4);
    REQUIRE(maybeTcpMeta->dstPort == htons(testPort));
    REQUIRE(maybeTcpMeta->srcPort != 0); // Ephemeral client port assigned by OS
    REQUIRE(maybeTcpMeta->srcIp != 0);
    REQUIRE(maybeTcpMeta->dstIp != 0);

    std::string received(reinterpret_cast<const char*>(maybeMsg->payload().data()), maybeMsg->payload().size());
    REQUIRE(received == testMsg);
}
