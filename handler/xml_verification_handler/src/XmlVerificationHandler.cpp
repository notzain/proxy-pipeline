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
#include <mutex>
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

        // If another thread (e.g. in ThreadPoolStrategy) is already driving the batch pool,
        // execute directly on the calling worker thread instead of serializing on a mutex.
        std::unique_lock<std::mutex> dispatchLock(m_dispatchMutex, std::try_to_lock);
        if (!dispatchLock.owns_lock()) {
            fn(0, totalItems);
            return;
        }

        auto trampoline = [](void* ctx, std::size_t begin, std::size_t end) {
            (*static_cast<Fn*>(ctx))(begin, end);
        };

        const std::size_t participants = m_workers.size() + 1;
        const std::size_t grain = std::max<std::size_t>(1, totalItems / (participants * 2));

        const std::uint32_t nextEpoch = m_epoch.load(std::memory_order_relaxed) + 1;
        m_taskCtx = &fn;
        m_taskFn = trampoline;
        m_grain.store(grain, std::memory_order_relaxed);
        m_totalItems.store(totalItems, std::memory_order_relaxed);
        m_completed.store(0, std::memory_order_relaxed);
        m_nextIndex.store(static_cast<std::uint64_t>(nextEpoch) << 32, std::memory_order_release);

        m_epoch.store(nextEpoch, std::memory_order_release);
        Common::Compat::atomic_notify_all(m_epoch);

        // Caller participates in stealing and executing chunks.
        executeChunks(nextEpoch);

        while (m_completed.load(std::memory_order_acquire) < totalItems) {
            cpuRelax();
        }
    }

private:
    void executeChunks(std::uint32_t expectedEpoch)
    {
        const std::size_t totalItems = m_totalItems.load(std::memory_order_acquire);
        const std::size_t grain = m_grain.load(std::memory_order_relaxed);
        std::uint64_t raw = m_nextIndex.load(std::memory_order_acquire);
        while (true) {
            if (static_cast<std::uint32_t>(raw >> 32) != expectedEpoch) {
                return;
            }
            const std::size_t begin = static_cast<std::size_t>(raw & 0xFFFFFFFFULL);
            if (begin >= totalItems) {
                return;
            }
            if (m_nextIndex.compare_exchange_weak(
                    raw, raw + grain, std::memory_order_acquire, std::memory_order_relaxed)) {
                const std::size_t end = std::min(begin + grain, totalItems);
                m_taskFn(m_taskCtx, begin, end);
                m_completed.fetch_add(end - begin, std::memory_order_release);
                raw = m_nextIndex.load(std::memory_order_acquire);
            }
        }
    }

    void runWorker()
    {
        std::uint32_t seenEpoch = 0;
        while (true) {
            std::uint32_t curEpoch = m_epoch.load(std::memory_order_acquire);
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

            executeChunks(curEpoch);
        }
    }

    std::mutex m_dispatchMutex;
    std::vector<std::thread> m_workers;
    alignas(64) std::atomic<std::uint32_t> m_epoch { 0 };
    std::atomic<bool> m_stop { false };
    alignas(64) std::atomic<std::uint64_t> m_nextIndex { 0 };
    alignas(64) std::atomic<std::size_t> m_completed { 0 };
    std::atomic<std::size_t> m_totalItems { 0 };
    std::atomic<std::size_t> m_grain { 1 };
    TaskFn m_taskFn { nullptr };
    void* m_taskCtx { nullptr };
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
        PROXY_LOG_DEBUG("Message from '{}' ({} bytes payload) verified against XSD schema. Forwarding to '{}'...",
            channelName, message.payload().size(), outputChannel().name());
        return forwardTo(outputChannel(), message);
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
    Common::Memory::SmallSpanBuffer<std::uint8_t, 128> validFlags(count);
    auto flagsSpan = validFlags.span(count);

    bool useBatchPool = (count >= 8 && m_batchPool != nullptr);
    if (useBatchPool) {
        if (m_externalThreadPoolDetected.load(std::memory_order_relaxed)) {
            useBatchPool = false;
        } else {
            const auto tid = std::this_thread::get_id();
            auto owner = m_primaryCallerThread.load(std::memory_order_relaxed);
            if (owner != tid) {
                auto emptyId = std::thread::id { };
                if (owner != emptyId
                    || (!m_primaryCallerThread.compare_exchange_strong(emptyId, tid, std::memory_order_relaxed)
                        && emptyId != tid)) {
                    m_externalThreadPoolDetected.store(true, std::memory_order_relaxed);
                    useBatchPool = false;
                }
            }
        }
    }

    if (useBatchPool) {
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

    Common::Memory::SmallSpanBuffer<std::size_t, 128> validIndices(count);
    std::size_t validCount = 0;

    for (std::size_t i = 0; i < count; ++i) {
        if (flagsSpan[i]) {
            validIndices[validCount++] = i;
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
        forwardSelectedBatchTo(outputChannel(), messages, validIndices.span(validCount), outResults);
    }
}

} // namespace Proxy::Handler

#endif // PROXY_HAS_LIBXML2
