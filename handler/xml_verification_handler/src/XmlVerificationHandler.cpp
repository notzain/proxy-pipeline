#include "XmlVerificationHandler.hpp"

#if defined(PROXY_HAS_LIBXML2) && PROXY_HAS_LIBXML2

#include "XmlSchemaValidator.hpp"
#include "backend/IBackend.hpp"
#include "backend/message/MessageView.hpp"
#include "common/compat/AtomicWait.hpp"
#include "common/diagnostics/RateLimitedLogging.hpp"
#include "common/memory/SmallSpanBuffer.hpp"
#include "core/config/Configuration.hpp"
#include "core/config/EmbeddedFile.hpp"
#include "log/Log.hpp"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <thread>

namespace Proxy::Handler {

namespace {

    inline void cpuRelax() noexcept
    {
#if defined(__x86_64__) || defined(_M_X64)
        __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(_M_ARM64)
        asm volatile("yield" ::: "memory");
#else
        std::this_thread::yield();
#endif
    }

} // namespace

/**
 * @brief Zero-allocation, Rayon-style work-stealing batch pool using spin-before-park
 * (`Common::Compat::atomic_wait`) and caller-thread participation.
 */
struct XmlVerificationHandler::BatchPool {
    using TaskFn = void (*)(void* ctx, std::size_t begin, std::size_t end);

    explicit BatchPool(std::size_t numThreads)
    {
        // Reserve 1 slot for the calling thread which also executes chunks.
        const std::size_t workerCount = numThreads > 1 ? numThreads - 1 : 0;
        m_workers.reserve(workerCount);
        for (std::size_t i = 0; i < workerCount; ++i) {
            m_workers.emplace_back([this]() { runWorker(); });
        }
    }

    ~BatchPool()
    {
        m_stop.store(true, std::memory_order_release);
        m_epoch.fetch_add(1, std::memory_order_release);
        Common::Compat::atomic_notify_all(m_epoch);
        for (auto& t : m_workers) {
            if (t.joinable()) {
                t.join();
            }
        }
    }

    template <typename Fn>
    void parallelFor(std::size_t totalItems, Fn&& fn)
    {
        if (m_workers.empty() || totalItems < 8) {
            fn(0, totalItems);
            return;
        }

        auto trampoline = [](void* ctx, std::size_t begin, std::size_t end) {
            (*static_cast<Fn*>(ctx))(begin, end);
        };

        const std::size_t participants = m_workers.size() + 1;
        const std::size_t grain = std::max<std::size_t>(1, totalItems / (participants * 2));

        m_taskCtx = &fn;
        m_taskFn = trampoline;
        m_totalItems = totalItems;
        m_grain = grain;
        m_nextIndex.store(0, std::memory_order_relaxed);
        m_completed.store(0, std::memory_order_relaxed);

        m_epoch.fetch_add(1, std::memory_order_release);
        Common::Compat::atomic_notify_all(m_epoch);

        // Caller participates in stealing and executing chunks.
        executeChunks(trampoline, &fn, totalItems, grain);

        while (m_completed.load(std::memory_order_acquire) < totalItems) {
            cpuRelax();
        }
    }

private:
    void executeChunks(TaskFn fn, void* ctx, std::size_t totalItems, std::size_t grain)
    {
        while (true) {
            const std::size_t begin = m_nextIndex.fetch_add(grain, std::memory_order_relaxed);
            if (begin >= totalItems) {
                return;
            }
            const std::size_t end = std::min(begin + grain, totalItems);
            fn(ctx, begin, end);
            m_completed.fetch_add(end - begin, std::memory_order_release);
        }
    }

    void runWorker()
    {
        std::uint64_t seenEpoch = 0;
        while (true) {
            std::uint64_t curEpoch = m_epoch.load(std::memory_order_acquire);
            if (curEpoch == seenEpoch) {
                // Adaptive spin-wait before parking so bursty batches wake in nanoseconds.
                for (int spin = 0; spin < 2048; ++spin) {
                    cpuRelax();
                    curEpoch = m_epoch.load(std::memory_order_acquire);
                    if (curEpoch != seenEpoch) {
                        break;
                    }
                }
                while (curEpoch == seenEpoch) {
                    if (m_stop.load(std::memory_order_acquire)) {
                        return;
                    }
                    Common::Compat::atomic_wait(m_epoch, seenEpoch, std::memory_order_acquire);
                    curEpoch = m_epoch.load(std::memory_order_acquire);
                }
            }

            if (m_stop.load(std::memory_order_acquire)) {
                return;
            }
            seenEpoch = curEpoch;

            executeChunks(m_taskFn, m_taskCtx, m_totalItems, m_grain);
        }
    }

    std::vector<std::thread> m_workers;
    alignas(64) std::atomic<std::uint64_t> m_epoch { 0 };
    std::atomic<bool> m_stop { false };
    alignas(64) std::atomic<std::size_t> m_nextIndex { 0 };
    alignas(64) std::atomic<std::size_t> m_completed { 0 };
    TaskFn m_taskFn { nullptr };
    void* m_taskCtx { nullptr };
    std::size_t m_totalItems { 0 };
    std::size_t m_grain { 1 };
};

XmlVerificationHandler::XmlVerificationHandler(::Backend::IBackend& backend)
    : Core::Handler::PipelineHandler(backend)
{
}

XmlVerificationHandler::~XmlVerificationHandler() = default;

bool XmlVerificationHandler::onConfigure(const Core::Config::Configuration& config)
{
    auto schemaResource = Core::Config::EmbeddedFile::fromConfig(config, "xml.xsd");
    if (!schemaResource.has_value()) {
        PROXY_LOG_ERROR("Missing mandatory configuration: 'xml.xsd_content' or 'xml.xsd_path'");
        return false;
    }

    m_validator = std::make_unique<XmlSchemaValidator>(*schemaResource);

    if (!isSchemaLoaded()) {
        PROXY_LOG_ERROR("Failed to compile XSD schema.");
        return false;
    }

    const std::size_t hw = std::thread::hardware_concurrency();
    const std::size_t defaultPoolSize = hw > 1 ? std::min<std::size_t>(hw, 8) : 1;
    const std::size_t poolSize = static_cast<std::size_t>(
        config.getOr<std::uint64_t>("xml.worker_threads", defaultPoolSize));
    if (poolSize > 1) {
        m_batchPool = std::make_unique<BatchPool>(poolSize);
    }

    return true;
}

bool XmlVerificationHandler::isSchemaLoaded() const noexcept
{
    return m_validator && m_validator->isLoaded();
}

bool XmlVerificationHandler::validate(Common::Compat::span<const std::byte> xmlData) const
{
    return m_validator && m_validator->validate(xmlData);
}

Backend::MessageResult XmlVerificationHandler::onMessageReceived(std::string_view channelName, const Backend::MessageView& message)
{
    if (validate(message.payload())) {
        const auto outputChannelName = outputChannel().name();
        PROXY_LOG_DEBUG("Message from '{}' ({} bytes payload) verified against XSD schema. Forwarding to '{}'...",
            channelName, message.payload().size(), outputChannelName);
        if (!outputChannel().send(message)) {
            PROXY_LOG_WARN("Failed to forward validated message to '{}'", outputChannelName);
        }
        return Backend::Forwarded { .channel = outputChannelName };
    }

    const auto rejected = m_rejectedCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (Common::Diagnostics::shouldLogEventCount(rejected)) {
        PROXY_LOG_WARN("Message from '{}' ({} bytes payload) REJECTED by XSD schema (count={}). Discarding message.",
            channelName, message.payload().size(), rejected);
    }
    return Backend::Dropped {
        .reason = "Rejected: XSD schema validation failure",
        .errorCode = 400
    };
}

void XmlVerificationHandler::onBatchReceived(
    std::string_view channelName,
    Common::Compat::span<const Backend::MessageView> messages,
    Common::Compat::span<Backend::MessageResult> outResults)
{
    if (messages.empty())
        return;

    const auto count = std::min(messages.size(), outResults.size());
    const auto outputChannelName = outputChannel().name();
    Common::Memory::SmallSpanBuffer<std::uint8_t, 64> validFlags(count);
    auto flagsSpan = validFlags.span(count);

    if (count >= 8 && m_batchPool) {
        m_batchPool->parallelFor(count, [&](std::size_t begin, std::size_t end) {
            for (std::size_t i = begin; i < end; ++i) {
                flagsSpan[i] = validate(messages[i].payload()) ? 1 : 0;
            }
        });
    } else {
        for (std::size_t i = 0; i < count; ++i) {
            flagsSpan[i] = validate(messages[i].payload()) ? 1 : 0;
        }
    }

    Common::Memory::SmallSpanBuffer<Backend::MessageView, 64> validMessages(count);
    std::size_t validCount = 0;

    for (std::size_t i = 0; i < count; ++i) {
        if (flagsSpan[i]) {
            validMessages[validCount++] = messages[i];
            outResults[i] = Backend::Forwarded { .channel = outputChannelName };
        } else {
            const auto rejected = m_rejectedCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if (Common::Diagnostics::shouldLogEventCount(rejected)) {
                PROXY_LOG_WARN("Message from '{}' ({} bytes payload) REJECTED by XSD schema (count={}). Discarding message.",
                    channelName, messages[i].payload().size(), rejected);
            }
            outResults[i] = Backend::Dropped {
                .reason = "Rejected: XSD schema validation failure",
                .errorCode = 400
            };
        }
    }

    if (validCount > 0) {
        outputChannel().sendBatch(validMessages.span(validCount));
    }
}

} // namespace Proxy::Handler

#endif // PROXY_HAS_LIBXML2
