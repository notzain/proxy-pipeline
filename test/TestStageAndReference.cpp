#include "FileEgressHandler.hpp"
#include "FileIngressHandler.hpp"
#include "TcpIngressConfig.hpp"
#include "XmlVerificationHandler.hpp"
#include "backend/inproc/InProcBackend.hpp"
#include "backend/message/IngressFrame.hpp"
#include "backend/message/MessageView.hpp"
#include "backend/shm/ShmBackend.hpp"
#include "backend/shm/ShmInputChannel.hpp"
#include "backend/shm/ShmOutputChannel.hpp"
#include "backend/shm/ShmRingBuffer.hpp"
#include "common/io/MappedFile.hpp"
#include "common/memory/ByteView.hpp"
#include "core/config/Configuration.hpp"
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/resource.h>
#include <vector>

TEST_CASE("IngressFrame MappedFileFrameBacking exposes file contents and settles Lease", "[mapped-file][ingress-frame]")
{
    const std::filesystem::path tmpFile = "/tmp/proxy_test_mapped_frame.bin";
    std::filesystem::remove(tmpFile);
    const std::string content(128 * 1024, 'X');
    {
        std::ofstream(tmpFile, std::ios::binary) << content;
    }

    auto mapped = Common::Io::MappedFile::open(tmpFile.string());
    REQUIRE(mapped.has_value());

    bool settled = false;
    Backend::Settlement observedOutcome = Backend::Settlement::Release;
    struct Ctx {
        bool* settled;
        Backend::Settlement* outcome;
    } ctx { &settled, &observedOutcome };

    Backend::Lease lease(
        &ctx,
        [](void* raw, Backend::Settlement outcome) noexcept {
            auto* c = static_cast<Ctx*>(raw);
            *c->settled = true;
            *c->outcome = outcome;
        });

    Backend::IngressFrame frame;
    frame.assign(std::move(*mapped), std::move(lease), Backend::PayloadFormat::Raw);
    REQUIRE(frame.backing().is<Backend::MappedFileFrameBacking>());
    REQUIRE(frame.isActive());
    CHECK(frame.size() == content.size());

    auto view = frame.resolveMessageView();
    REQUIRE(view.has_value());
    CHECK(view->payload().size() == content.size());
    CHECK(view->token() != nullptr);

    frame.ack();
    CHECK(settled);
    CHECK(observedOutcome == Backend::Settlement::Ack);
    CHECK_FALSE(frame.isActive());

    std::filesystem::remove(tmpFile);
}

#if defined(PROXY_HAS_LIBXML2) && PROXY_HAS_LIBXML2

TEST_CASE("SHM transparently stages >64KB XML payloads into MappedFileFrameBacking", "[mapped-file][shm]")
{
    const std::string rawShmPath = "/tmp/test_mapped_ref_raw.dat";
    const std::string verifiedShmPath = "/tmp/test_mapped_ref_verified.dat";
    std::filesystem::remove(rawShmPath);
    std::filesystem::remove(verifiedShmPath);

    const std::string xsdSchema = R"(<?xml version="1.0" encoding="UTF-8"?>
<xs:schema xmlns:xs="http://www.w3.org/2001/XMLSchema">
    <xs:element name="order">
        <xs:complexType>
            <xs:sequence>
                <xs:element name="customer" type="xs:string"/>
                <xs:element name="item" type="xs:string"/>
                <xs:element name="quantity" type="xs:positiveInteger"/>
            </xs:sequence>
        </xs:complexType>
    </xs:element>
</xs:schema>)";

    const std::string largeItem(1024 * 1024, 'A');
    const std::string validLargeXml = "<order><customer>Alice</customer><item>" + largeItem + "</item><quantity>5</quantity></order>";
    const std::string invalidLargeXml = "<order><customer>Alice</customer><item>" + largeItem + "</item><quantity>INVALID</quantity></order>";

    {
        Proxy::Backend::Shm::ShmBackend backend;
        auto outRaw = std::make_unique<Proxy::Backend::Shm::ShmOutputChannel>("raw_out", rawShmPath, 8);
        auto inRaw = std::make_unique<Proxy::Backend::Shm::ShmInputChannel>("raw_in", rawShmPath, 8);
        auto outVerified = std::make_unique<Proxy::Backend::Shm::ShmOutputChannel>("verified_out", verifiedShmPath, 8);
        auto inVerified = std::make_unique<Proxy::Backend::Shm::ShmInputChannel>("verified_in", verifiedShmPath, 8);

        auto* rawInChan = inRaw.get();
        backend.channels().registerInputChannel(std::move(inRaw));
        backend.channels().registerOutputChannel(std::move(outVerified));
        Proxy::Handler::XmlVerificationHandler verifier(backend);
        Core::Config::Configuration cfg;
        cfg.set("input_channels", std::vector<std::string> { "raw_in" });
        cfg.set("output_channels", std::vector<std::string> { "verified_out" });
        cfg.set("xml.xsd_content", xsdSchema);
        REQUIRE(verifier.configure(cfg));

        // 1. Send valid 1 MB MessageView over SHM -> MappedFileFrameBacking
        const Backend::MessageView validView { Common::Memory::ByteView(validLargeXml) };
        REQUIRE(outRaw->sendWithStatus(validView) == ::Backend::ChannelSendStatus::Success);

        ::Backend::IngressFrame rawFrame;
        REQUIRE(rawInChan->receiveFrame(rawFrame, std::chrono::milliseconds(50)).isOk());
        auto rawMsg = rawFrame.resolveMessageView();
        REQUIRE(rawMsg.has_value());
        REQUIRE((rawFrame.backing().is<Backend::MappedFileFrameBacking>() || rawFrame.backing().is<Backend::LeasedFrameBacking>()));
        CHECK(rawMsg->payload().size() == validLargeXml.size());

        const std::array<std::size_t, 1> validIdx = { 0 };
        verifier.processFrames(
            "raw_in",
            Common::Compat::span<const Backend::IngressFrame>(&rawFrame, 1),
            validIdx,
            Common::Compat::span<const Backend::MessageView>(&*rawMsg, 1));

        ::Backend::IngressFrame verifiedFrame;
        REQUIRE(inVerified->receiveFrame(verifiedFrame, std::chrono::milliseconds(50)).isOk());
        auto verifiedMsg = verifiedFrame.resolveMessageView();
        REQUIRE(verifiedMsg.has_value());
        REQUIRE((verifiedFrame.backing().is<Backend::MappedFileFrameBacking>() || verifiedFrame.backing().is<Backend::LeasedFrameBacking>()));
        CHECK(verifiedMsg->payload().size() == validLargeXml.size());
        verifiedFrame.ack();

        // 2. Send invalid 1 MB MessageView over SHM -> rejected & settled cleanly
        const Backend::MessageView invalidView { Common::Memory::ByteView(invalidLargeXml) };
        REQUIRE(outRaw->sendWithStatus(invalidView) == ::Backend::ChannelSendStatus::Success);

        REQUIRE(rawInChan->receiveFrame(rawFrame, std::chrono::milliseconds(50)).isOk());
        rawMsg = rawFrame.resolveMessageView();
        REQUIRE(rawMsg.has_value());
        verifier.processFrames(
            "raw_in",
            Common::Compat::span<const Backend::IngressFrame>(&rawFrame, 1),
            validIdx,
            Common::Compat::span<const Backend::MessageView>(&*rawMsg, 1));

        ::Backend::IngressFrame extraFrame;
        CHECK_FALSE(inVerified->receiveFrame(extraFrame, std::chrono::milliseconds(10)).isOk());
    }

    std::filesystem::remove(rawShmPath);
    std::filesystem::remove(verifiedShmPath);
}

TEST_CASE("End-to-end FileIngress -> SHM -> XmlVerification -> SHM -> FileEgress for 1MB XML", "[mapped-file][shm]")
{
    const std::filesystem::path watchDir = "/tmp/proxy_test_watch_dir";
    const std::filesystem::path outputDir = "/tmp/proxy_test_output_dir";
    const std::string rawShmPath = "/tmp/test_e2e_stage_raw.dat";
    const std::string verifiedShmPath = "/tmp/test_e2e_stage_verified.dat";

    std::filesystem::remove_all(watchDir);
    std::filesystem::remove_all(outputDir);
    std::filesystem::remove(rawShmPath);
    std::filesystem::remove(verifiedShmPath);
    std::filesystem::create_directories(watchDir);

    const std::string xsdSchema = R"(<?xml version="1.0" encoding="UTF-8"?>
<xs:schema xmlns:xs="http://www.w3.org/2001/XMLSchema">
    <xs:element name="order">
        <xs:complexType>
            <xs:sequence>
                <xs:element name="customer" type="xs:string"/>
                <xs:element name="item" type="xs:string"/>
                <xs:element name="quantity" type="xs:positiveInteger"/>
            </xs:sequence>
        </xs:complexType>
    </xs:element>
</xs:schema>)";

    const std::string largeItem(1024 * 1024, 'M');
    const std::string validXml = "<order><customer>Bob</customer><item>" + largeItem + "</item><quantity>7</quantity></order>";
    const std::string invalidXml = "<order><customer>Bob</customer><item>" + largeItem + "</item><quantity>BAD</quantity></order>";

    {
        std::ofstream(watchDir / "01_valid.xml", std::ios::binary) << validXml;
        std::ofstream(watchDir / "02_invalid.xml", std::ios::binary) << invalidXml;
    }

    {
        Proxy::Backend::Shm::ShmBackend backend;
        auto outRaw = std::make_unique<Proxy::Backend::Shm::ShmOutputChannel>("raw_out", rawShmPath, 8);
        auto inRaw = std::make_unique<Proxy::Backend::Shm::ShmInputChannel>("raw_in", rawShmPath, 8);
        auto outVerified = std::make_unique<Proxy::Backend::Shm::ShmOutputChannel>("verified_out", verifiedShmPath, 8);
        auto inVerified = std::make_unique<Proxy::Backend::Shm::ShmInputChannel>("verified_in", verifiedShmPath, 8);

        auto* rawInChan = inRaw.get();
        auto* verifiedInChan = inVerified.get();
        backend.channels().registerOutputChannel(std::move(outRaw));
        backend.channels().registerInputChannel(std::move(inRaw));
        backend.channels().registerOutputChannel(std::move(outVerified));
        backend.channels().registerInputChannel(std::move(inVerified));

        Proxy::Handler::FileIngressHandler ingress(backend);
        Core::Config::Configuration ingCfg;
        ingCfg.set("output_channels", std::vector<std::string> { "raw_out" });
        ingCfg.set("file.watch_dir", watchDir.string());
        ingCfg.set("file.poll_interval_ms", "1");
        REQUIRE(ingress.configure(ingCfg));

        Proxy::Handler::XmlVerificationHandler verifier(backend);
        Core::Config::Configuration verCfg;
        verCfg.set("input_channels", std::vector<std::string> { "raw_in" });
        verCfg.set("output_channels", std::vector<std::string> { "verified_out" });
        verCfg.set("xml.xsd_content", xsdSchema);
        REQUIRE(verifier.configure(verCfg));

        Proxy::Handler::FileEgressHandler egress(backend);
        Core::Config::Configuration egCfg;
        egCfg.set("input_channels", std::vector<std::string> { "verified_in" });
        egCfg.set("file.output_dir", outputDir.string());
        REQUIRE(egress.configure(egCfg));

#if defined(__linux__)
        const std::filesystem::path stagingDir = "/dev/shm/proxy_stage";
#else
        const std::filesystem::path stagingDir = "/tmp/proxy_stage";
#endif
        auto listStagedFiles = [&]() {
            std::vector<std::filesystem::path> files;
            std::error_code ec;
            if (!std::filesystem::exists(stagingDir, ec)) {
                return files;
            }
            for (const auto& entry : std::filesystem::directory_iterator(stagingDir, ec)) {
                if (!ec && entry.is_regular_file(ec)) {
                    files.push_back(entry.path());
                }
            }
            std::sort(files.begin(), files.end());
            return files;
        };
        const auto baselineStaged = listStagedFiles();

        // 1. Ingress maps both 1 MB files and sends them via SHM
        ingress.step();
        CHECK(std::filesystem::is_empty(watchDir));
        const auto afterIngress = listStagedFiles();
        REQUIRE(afterIngress.size() >= 2);

        // 2. Verifier processes both via processFrames (transparent resolveMessageView + settle)
        for (int i = 0; i < 2; ++i) {
            ::Backend::IngressFrame rawFrame;
            REQUIRE(rawInChan->receiveFrame(rawFrame, std::chrono::milliseconds(50)).isOk());
            auto rawMsg = rawFrame.resolveMessageView();
            REQUIRE(rawMsg.has_value());
            const std::array<std::size_t, 1> idx = { 0 };
            verifier.processFrames(
                "raw_in",
                Common::Compat::span<const Backend::IngressFrame>(&rawFrame, 1),
                idx,
                Common::Compat::span<const Backend::MessageView>(&*rawMsg, 1));
        }

        // Invalid XML's staged file was unlinked if one-off, or recycled if pooled; valid XML's staged file was reused (not remade)
        const auto afterVerifier = listStagedFiles();
        for (const auto& p : afterVerifier) {
            CHECK(std::find(afterIngress.begin(), afterIngress.end(), p) != afterIngress.end());
        }

        // 3. Egress receives only the valid 1 MB message and writes it to outputDir
        ::Backend::IngressFrame verFrame;
        REQUIRE(verifiedInChan->receiveFrame(verFrame, std::chrono::milliseconds(50)).isOk());
        auto verMsg = verFrame.resolveMessageView();
        REQUIRE(verMsg.has_value());
        const std::array<std::size_t, 1> egIdx = { 0 };
        egress.processFrames(
            "verified_in",
            Common::Compat::span<const Backend::IngressFrame>(&verFrame, 1),
            egIdx,
            Common::Compat::span<const Backend::MessageView>(&*verMsg, 1));

        // Verify no one-off shm_stage_* files remain leaked
        for (const auto& p : listStagedFiles()) {
            CHECK(p.filename().string().rfind("shm_stage_", 0) != 0);
        }

        ::Backend::IngressFrame extraFrame;
        CHECK_FALSE(verifiedInChan->receiveFrame(extraFrame, std::chrono::milliseconds(10)).isOk());

        std::vector<std::filesystem::path> outFiles;
        for (const auto& entry : std::filesystem::directory_iterator(outputDir)) {
            outFiles.push_back(entry.path());
        }
        REQUIRE(outFiles.size() == 1);
        auto mappedOut = Common::Io::MappedFile::open(outFiles[0].string());
        REQUIRE(mappedOut.has_value());
        std::string outContent(reinterpret_cast<const char*>(mappedOut->span().data()), mappedOut->size());
        CHECK(outContent == validXml);
    }

    std::filesystem::remove_all(watchDir);
    std::filesystem::remove_all(outputDir);
    std::filesystem::remove(rawShmPath);
    std::filesystem::remove(verifiedShmPath);
}

#endif

TEST_CASE("FileIngressHandler handles 0-byte files and delete_source=false deduplication", "[mapped-file][file-ingress]")
{
    const std::filesystem::path watchDir = "/tmp/proxy_test_watch_dedup";
    const std::string shmPath = "/tmp/test_file_ingress_dedup.dat";
    std::filesystem::remove_all(watchDir);
    std::filesystem::remove(shmPath);
    std::filesystem::create_directories(watchDir);

    {
        std::ofstream(watchDir / "empty.bin", std::ios::binary);
        std::ofstream(watchDir / "small.bin", std::ios::binary) << "hello";
    }

    {
        Proxy::Backend::Shm::ShmBackend backend;
        auto out = std::make_unique<Proxy::Backend::Shm::ShmOutputChannel>("out", shmPath, 8);
        auto in = std::make_unique<Proxy::Backend::Shm::ShmInputChannel>("in", shmPath, 8);
        auto* inChan = in.get();
        backend.channels().registerOutputChannel(std::move(out));
        backend.channels().registerInputChannel(std::move(in));

        Proxy::Handler::FileIngressHandler ingress(backend);
        Core::Config::Configuration cfg;
        cfg.set("output_channels", std::vector<std::string> { "out" });
        cfg.set("file.watch_dir", watchDir.string());
        cfg.set("file.delete_source", "false");
        cfg.set("file.poll_interval_ms", "1");
        REQUIRE(ingress.configure(cfg));

        ingress.step();
        CHECK(std::filesystem::exists(watchDir / "empty.bin"));
        CHECK(std::filesystem::exists(watchDir / "small.bin"));

        ::Backend::IngressFrame f1;
        ::Backend::IngressFrame f2;
        REQUIRE(inChan->receiveFrame(f1, std::chrono::milliseconds(50)).isOk());
        REQUIRE(inChan->receiveFrame(f2, std::chrono::milliseconds(50)).isOk());
        auto m1 = f1.resolveMessageView();
        auto m2 = f2.resolveMessageView();
        REQUIRE(m1.has_value());
        REQUIRE(m2.has_value());
        CHECK(m1->payload().empty());
        CHECK(m2->payload().size() == 5);

        // Second poll must not re-send already forwarded files
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        ingress.step();
        ::Backend::IngressFrame f3;
        CHECK_FALSE(inChan->receiveFrame(f3, std::chrono::milliseconds(10)).isOk());
    }

    std::filesystem::remove_all(watchDir);
    std::filesystem::remove(shmPath);
}

TEST_CASE("Multi-hop SHM forwarding reuses refcounted staged file without re-staging", "[mapped-file][shm]")
{
#if defined(__linux__)
    const std::filesystem::path stagingDir = "/dev/shm/proxy_stage";
#else
    const std::filesystem::path stagingDir = "/tmp/proxy_stage";
#endif
    const std::string shm1 = "/tmp/test_multihop_reuse_1.dat";
    const std::string shm2 = "/tmp/test_multihop_reuse_2.dat";
    std::filesystem::remove(shm1);
    std::filesystem::remove(shm2);

    auto listStagedFiles = [&]() {
        std::vector<std::filesystem::path> files;
        std::error_code ec;
        if (!std::filesystem::exists(stagingDir, ec)) {
            return files;
        }
        for (const auto& entry : std::filesystem::directory_iterator(stagingDir, ec)) {
            if (!ec && entry.is_regular_file(ec)) {
                files.push_back(entry.path());
            }
        }
        std::sort(files.begin(), files.end());
        return files;
    };

    const auto baselineFiles = listStagedFiles();
    const std::string payload(256 * 1024, 'R');
    {
        Proxy::Backend::Shm::ShmOutputChannel out1("out1", shm1, 8);
        Proxy::Backend::Shm::ShmInputChannel in1("in1", shm1, 8);
        Proxy::Backend::Shm::ShmOutputChannel out2("out2", shm2, 8);
        Proxy::Backend::Shm::ShmInputChannel in2("in2", shm2, 8);

        const Backend::MessageView initialView { Common::Memory::ByteView(payload) };
        REQUIRE(out1.sendWithStatus(initialView) == ::Backend::ChannelSendStatus::Success);

        const auto afterHop1Send = listStagedFiles();
        REQUIRE_FALSE(afterHop1Send.empty());
        std::filesystem::path stagedFile = afterHop1Send.front();
        for (const auto& p : afterHop1Send) {
            if (std::find(baselineFiles.begin(), baselineFiles.end(), p) == baselineFiles.end()) {
                stagedFile = p;
                break;
            }
        }
        REQUIRE(std::filesystem::exists(stagedFile));

        ::Backend::IngressFrame hop1Frame;
        REQUIRE(in1.receiveFrame(hop1Frame, std::chrono::milliseconds(50)).isOk());
        auto hop1Msg = hop1Frame.resolveMessageView();
        REQUIRE(hop1Msg.has_value());
        REQUIRE((hop1Frame.backing().is<Backend::MappedFileFrameBacking>() || hop1Frame.backing().is<Backend::LeasedFrameBacking>()));

        // Forward hop1Msg to out2 -> must reuse the exact same staged file (no new file created)
        REQUIRE(out2.sendWithStatus(*hop1Msg) == ::Backend::ChannelSendStatus::Success);
        CHECK(listStagedFiles() == afterHop1Send);

        // Settle hop1 (refCount 2 -> 1): stagedFile must still exist for hop2
        hop1Frame.ack();
        CHECK(std::filesystem::exists(stagedFile));

        ::Backend::IngressFrame hop2Frame;
        REQUIRE(in2.receiveFrame(hop2Frame, std::chrono::milliseconds(50)).isOk());
        auto hop2Msg = hop2Frame.resolveMessageView();
        REQUIRE(hop2Msg.has_value());
        REQUIRE((hop2Frame.backing().is<Backend::MappedFileFrameBacking>() || hop2Frame.backing().is<Backend::LeasedFrameBacking>()));
        CHECK(hop2Msg->payload().size() == payload.size());
        CHECK(std::memcmp(hop2Msg->payload().data(), payload.data(), payload.size()) == 0);

        // Settle hop2 (refCount 1 -> 0): pooled file remains for reuse; no one-off shm_stage_* files leaked
        hop2Frame.ack();
        CHECK(listStagedFiles() == afterHop1Send);

        // Sending another message reuses the pooled file without creating new files
        REQUIRE(out1.sendWithStatus(initialView) == ::Backend::ChannelSendStatus::Success);
        CHECK(listStagedFiles() == afterHop1Send);
        REQUIRE(in1.receiveFrame(hop1Frame, std::chrono::milliseconds(50)).isOk());
        hop1Frame.ack();
    }

    std::filesystem::remove(shm1);
    std::filesystem::remove(shm2);
}

TEST_CASE("StagedFilePool handles growSlot failure without null dereference", "[mapped-file][shm][grow-fail]")
{
    const std::string shmPath = "/tmp/test_pool_grow_fail.dat";
    std::filesystem::remove(shmPath);

    {
        Proxy::Backend::Shm::ShmRingBuffer ring(shmPath, 8);
        REQUIRE(ring.isValid());

        // 1. Warm pool slot 0 at 256 KB
        const std::string smallPayload(256 * 1024, 'A');
        REQUIRE(ring.push(Common::Memory::ByteView(smallPayload), nullptr, Backend::PayloadFormat::Raw));
        Backend::IngressFrame f1;
        REQUIRE(ring.popFrame(f1) == smallPayload.size());
        f1.ack();

        // 2. Lower RLIMIT_FSIZE so growSlot's ftruncate(3 MB) fails even if slot was pre-grown to 1 MB
        struct RlimitGuard {
            rlimit prevLimit { };
            void (*prevSig)(int) { SIG_DFL };
            bool active { false };

            ~RlimitGuard()
            {
                if (active) {
                    ::setrlimit(RLIMIT_FSIZE, &prevLimit);
                    std::signal(SIGXFSZ, prevSig);
                }
            }
        } guard;

        REQUIRE(::getrlimit(RLIMIT_FSIZE, &guard.prevLimit) == 0);
        guard.prevSig = std::signal(SIGXFSZ, SIG_IGN);

        struct rlimit tightLimit = guard.prevLimit;
        tightLimit.rlim_cur = 1500 * 1024;
        REQUIRE(::setrlimit(RLIMIT_FSIZE, &tightLimit) == 0);
        guard.active = true;

        const std::string largePayload(3 * 1024 * 1024, 'B');
        CHECK_FALSE(ring.push(Common::Memory::ByteView(largePayload), nullptr, Backend::PayloadFormat::Raw));

        ::setrlimit(RLIMIT_FSIZE, &guard.prevLimit);
        std::signal(SIGXFSZ, guard.prevSig);
        guard.active = false;

        // 3. Subsequent send still works cleanly
        REQUIRE(ring.push(Common::Memory::ByteView(smallPayload), nullptr, Backend::PayloadFormat::Raw));
        Backend::IngressFrame f2;
        REQUIRE(ring.popFrame(f2) == smallPayload.size());
        f2.ack();
    }

    std::filesystem::remove(shmPath);
}

TEST_CASE("InProcBackend transfers oversized (>64 KB) raw payloads cleanly", "[inproc]")
{
    Proxy::Backend::InProc::InProcBackend backend;
    Core::Config::Configuration cfg;
    auto out = backend.createOutputChannel("oversized_inproc", cfg);
    auto in = backend.createInputChannel("oversized_inproc", cfg);
    REQUIRE(out);
    REQUIRE(in);

    const std::size_t payloadSize = 128 * 1024;
    std::vector<std::byte> payload(payloadSize);
    for (std::size_t i = 0; i < payloadSize; ++i) {
        payload[i] = static_cast<std::byte>((i * 31) & 0xFF);
    }

    const Backend::MessageView msg(
        Common::Compat::span<const std::byte>(payload.data(), payload.size()),
        {},
        123456789ULL);
    const auto sendStatus = out->sendWithStatus(msg);
    REQUIRE(sendStatus == Backend::ChannelSendStatus::Success);

    std::vector<Backend::IngressFrame> frames(4);
    const auto received = in->receiveBatch(
        Common::Compat::span<Backend::IngressFrame>(frames.data(), frames.size()),
        std::chrono::milliseconds(10));
    REQUIRE(received.isOk());
    REQUIRE(received.unwrap() == 1);
    REQUIRE(frames[0].payload().size() == payloadSize);
    CHECK(std::equal(payload.begin(), payload.end(), frames[0].payload().begin(), frames[0].payload().end()));
    frames[0].ack();
}

TEST_CASE("TcpIngressConfig exposes ingress.max_frame_size", "[tcp]")
{
    Proxy::Handler::TcpIngressConfig cfg;
    CHECK(cfg.maxFrameSize.value() == 16 * 1024 * 1024);

    Core::Config::Configuration configStore;
    configStore.set("ingress.max_frame_size", std::to_string(64 * 1024 * 1024));
    cfg.load(configStore);
    CHECK(cfg.maxFrameSize.value() == 64 * 1024 * 1024);
}
