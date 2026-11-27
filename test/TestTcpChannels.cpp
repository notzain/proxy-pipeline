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
    Backend::IngressFrame frame;

    auto res = inChannel.receiveFrame(frame, 500ms);
    REQUIRE(res.isOk());

    constexpr std::size_t preambleSize = sizeof(Backend::EnvelopeHeader) + sizeof(TcpMetadata);
    REQUIRE(frame.size() == preambleSize + testMsg.size());

    // Verify MessageView correctly decodes envelope and metadata
    auto maybeMsg = Backend::MessageView::from(frame.payload());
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

TEST_CASE("TcpInputChannel drains all frames when client sends burst and disconnects immediately", "[tcp][channels]")
{
    constexpr std::uint16_t testPort = 19877;

    auto parser = std::make_unique<Framing::LengthFramingParser>(Framing::LengthFramingConfig {
        4, Framing::Endianness::Big, false });
    TcpInputChannel inChannel("tcp_in_disconnect", "127.0.0.1", testPort, std::move(parser));
    REQUIRE(inChannel.isListening());

    constexpr int frameCount = 20;
    {
        auto encoder = std::make_unique<Framing::LengthFramingEncoder>(Framing::LengthFramingConfig {
            4, Framing::Endianness::Big, false });
        TcpOutputChannel outChannel("tcp_out_disconnect", "127.0.0.1", testPort, std::move(encoder));
        for (int i = 0; i < frameCount; ++i) {
            const std::string payload = "burst_frame_" + std::to_string(i);
            const auto span = Common::Compat::span<const std::byte>(
                reinterpret_cast<const std::byte*>(payload.data()),
                payload.size());
            REQUIRE(outChannel.send(span));
        }
    } // outChannel closes socket immediately before inChannel polls

    std::vector<std::string> received;
    std::vector<Backend::IngressFrame> batch(8);
    for (int attempt = 0; attempt < 20 && static_cast<int>(received.size()) < frameCount; ++attempt) {
        auto res = inChannel.receiveBatch(
            Common::Compat::span<Backend::IngressFrame>(batch.data(), batch.size()),
            50ms);
        if (!res.isOk()) {
            continue;
        }
        const std::size_t n = res.unwrap();
        for (std::size_t i = 0; i < n; ++i) {
            auto view = batch[i].resolveMessageView();
            REQUIRE(view.has_value());
            received.emplace_back(
                reinterpret_cast<const char*>(view->payload().data()),
                view->payload().size());
            batch[i].ack();
        }
    }

    REQUIRE(received.size() == frameCount);
    for (int i = 0; i < frameCount; ++i) {
        CHECK(received[static_cast<std::size_t>(i)] == ("burst_frame_" + std::to_string(i)));
    }
}
