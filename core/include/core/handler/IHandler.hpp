#pragma once

#include "backend/channel/IInputChannel.hpp"
#include "backend/channel/IOutputChannel.hpp"
#include "backend/memory/Lease.hpp"
#include "common/compat/Span.hpp"
#include "common/memory/Borrow.hpp"
#include "core/config/Configuration.hpp"
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string_view>
#include <type_traits>
#include <vector>

#include "backend/message/MessageResult.hpp"
#include "core/handler/HandlerTraits.hpp"

namespace Backend {
class IConfig;
class IBackend;
class MessageView;
} // namespace Backend

namespace Core::Handler {

/**
 * @brief Universal base handler managing input and output channels and message dispatch.
 *
 * IHandler provides:
 * - Configuration & Channel Binding: configure() creates and binds backend channels.
 * - Ingress: Registers IInputChannel instances, dispatches received messages via onMessageReceived().
 * - Egress: Registration of IOutputChannel instances returning non-owning pointers for direct sending.
 * - Background work: Periodic step() hook.
 *
 * Sequential execution invokes handler callbacks and step() serially. Dedicated-thread and
 * thread-pool execution may invoke callbacks concurrently and run step() concurrently with
 * callbacks. Handlers using those modes must synchronize shared state unless
 * execution.serialize_handler_access is enabled.
 */
class IHandler {
public:
    using Timeout = std::chrono::milliseconds;

    /**
     * @brief Constructs a handler with its transport backend.
     *
     * @param backend Backend used to create channels and report message results.
     */
    explicit IHandler(::Backend::IBackend& backend) noexcept;

    /**
     * @brief Virtual destructor for safe polymorphic deletion.
     */
    virtual ~IHandler();

    /**
     * @brief Configures the handler from a Configuration store and initializes channels.
     *
     * Delegates to the protected onConfigure() hook for subclass-specific setup.
     *
     * @param config Strongly-typed key-value configuration.
     * @return true If configuration and channel initialization succeeded, false otherwise.
     */
    bool configure(const Config::Configuration& config);

    // --- Input Channel Management (Ingress) ---

    /**
     * @brief Registers an input channel to be polled by the handler event loop.
     *
     * @param channel The input channel instance (which owns its name).
     * @return Common::Memory::Borrow<::Backend::IInputChannel> Rebindable, non-null borrow of the registered channel.
     */
    Common::Memory::Borrow<::Backend::IInputChannel> registerInputChannel(std::unique_ptr<::Backend::IInputChannel> channel);

    /**
     * @brief Creates and registers an input channel from backend and configuration.
     *
     * @param channelName Logical name of the channel.
     * @param config Configuration store.
     * @return Common::Memory::Borrow<::Backend::IInputChannel> Borrowed reference to the bound channel.
     * @throws std::runtime_error if channel creation fails.
     */
    Common::Memory::Borrow<::Backend::IInputChannel> bindInputChannel(
        std::string_view channelName,
        const Config::Configuration& config);

    /**
     * @brief Attempts to create and register an input channel from backend and configuration.
     *
     * @param channelName Logical name of the channel.
     * @param config Configuration store.
     * @return std::optional<Common::Memory::Borrow<::Backend::IInputChannel>> Borrowed reference or std::nullopt.
     */
    std::optional<Common::Memory::Borrow<::Backend::IInputChannel>> tryBindInputChannel(
        std::string_view channelName,
        const Config::Configuration& config) noexcept;

    /**
     * @brief Creates and registers an output channel from backend and configuration.
     *
     * @param channelName Logical name of the channel.
     * @param config Configuration store.
     * @return Common::Memory::Borrow<::Backend::IOutputChannel> Borrowed reference to the bound channel.
     * @throws std::runtime_error if channel creation fails.
     */
    Common::Memory::Borrow<::Backend::IOutputChannel> bindOutputChannel(
        std::string_view channelName,
        const Config::Configuration& config);

    /**
     * @brief Attempts to create and register an output channel from backend and configuration.
     *
     * @param channelName Logical name of the channel.
     * @param config Configuration store.
     * @return std::optional<Common::Memory::Borrow<::Backend::IOutputChannel>> Borrowed reference or std::nullopt.
     */
    std::optional<Common::Memory::Borrow<::Backend::IOutputChannel>> tryBindOutputChannel(
        std::string_view channelName,
        const Config::Configuration& config) noexcept;

    /**
     * @brief Visits registered input channels without exposing their ownership storage.
     *
     * @param visitor Callable receiving each input channel.
     */
    template <typename Visitor,
        std::enable_if_t<std::is_invocable_v<Visitor&, ::Backend::IInputChannel&>, int> = 0>
    void forEachInputChannel(Visitor&& visitor) const
    {
        for (const auto& inputChannel : m_inputChannels) {
            std::invoke(visitor, *inputChannel);
        }
    }

    /**
     * @brief Pauses message reception across all registered input channels.
     *
     * Invoked when downstream backpressure triggers.
     */
    void pauseAllIngress() noexcept;

    /**
     * @brief Resumes message reception across all registered input channels.
     *
     * Invoked when downstream backpressure clears.
     */
    void resumeAllIngress() noexcept;

    /**
     * @brief Checks if input channels are currently paused due to backpressure.
     */
    [[nodiscard]] bool isIngressPaused() const noexcept;

    /**
     * @brief Gets the number of registered input channels.
     */
    [[nodiscard]] std::size_t inputChannelCount() const noexcept;

    /**
     * @brief Ingress callback invoked when an enveloped message has been received on an input channel.
     *
     * Subclasses interested in processing incoming messages override this.
     * Default implementation returns Consumed.
     *
     * @param channelName Name of the channel that received the message.
     * @param message Validated non-owning view of the envelope, metadata, and payload.
     * @return MessageResult Strongly-typed result (Forwarded, Consumed, or Dropped).
     */
    [[nodiscard]] virtual ::Backend::MessageResult onMessageReceived(std::string_view channelName, const Backend::MessageView& message);

    /**
     * @brief Ingress callback invoked when a batch of enveloped messages has been received on an input channel.
     *
     * Handlers can override this to perform batched validation and vectorized egress dispatching.
     * Default implementation iterates over onMessageReceived().
     *
     * @param channelName Name of the channel that received the messages.
     * @param messages Non-owning views of the received messages.
     * @param outResults Output span populated with one result per message in input order.
     */
    virtual void onBatchReceived(
        std::string_view channelName,
        Common::Compat::span<const Backend::MessageView> messages,
        Common::Compat::span<::Backend::MessageResult> outResults);

    /**
     * @brief Dispatches a received batch of messages to the handler.
     *
     * Invokes the batch callback and reports each returned result alongside its corresponding
     * message to the injected backend. This is the handler-level dispatch boundary for
     * message-age telemetry; calling onMessageReceived() or onBatchReceived() directly bypasses it.
     *
     * After the handler returns, every non-empty lease is settled from its result:
     * Dropped settles Reject; Forwarded and Consumed settle Ack. If the handler throws,
     * leases remain unsettled and are released for redelivery by their owner.
     *
     * @param channelName Name of the channel that received the messages.
     * @param messages Non-owning views of the received messages.
     * @param leases Ownership leases parallel to `messages` (empty for transports owning their buffers).
     */
    void processBatch(
        std::string_view channelName,
        Common::Compat::span<const Backend::MessageView> messages,
        Common::Compat::span<::Backend::Lease> leases = { });

    // --- Output Channel Management (Egress) ---

    /**
     * @brief Transmits a message through the output channel, automatically coordinating ingress backpressure.
     *
     * If the channel returns HighWatermarkReached, pauseAllIngress() is automatically invoked.
     * If the channel returns Success and ingress was paused, resumeAllIngress() is automatically invoked.
     *
     * @param channel Destination output channel.
     * @param message Message payload span to transmit.
     * @return ChannelSendStatus The transmission result returned by the channel.
     */
    ::Backend::ChannelSendStatus forwardWithBackpressure(
        ::Backend::IOutputChannel& channel,
        Common::Compat::span<const std::byte> message);

    /**
     * @brief Transmits an in-flight MessageView through the output channel, automatically coordinating ingress backpressure.
     */
    ::Backend::ChannelSendStatus forwardWithBackpressure(
        ::Backend::IOutputChannel& channel,
        const Backend::MessageView& message);

    /**
     * @brief Registers an output channel to be managed by the handler.
     *
     * @param channel The output channel instance.
     * @return Common::Memory::Borrow<::Backend::IOutputChannel> Rebindable, non-null borrow of the registered channel.
     */
    Common::Memory::Borrow<::Backend::IOutputChannel> registerOutputChannel(std::unique_ptr<::Backend::IOutputChannel> channel);

    // --- Operational Metadata & Classification ---

    /**
     * @brief Declares the high-level role of this handler in pipeline topology.
     *
     * @return HandlerRole (Processor by default; Generator, ExternalIngress, or ExternalEgress).
     */
    [[nodiscard]] virtual HandlerRole role() const noexcept { return HandlerRole::Processor; }

    /**
     * @brief Declares the external network or application protocol utilized by this handler.
     *
     * @return HandlerProtocol (None by default; Udp, Http, etc.).
     */
    [[nodiscard]] virtual HandlerProtocol protocol() const noexcept { return HandlerProtocol::None; }

    // --- Periodic Processing Hook ---

    /**
     * @brief Periodic step callback executed on each iteration of the event loop.
     *
     * Handlers that need to perform background work, periodic sending, etc., can override this.
     * In parallel execution models this may overlap message callbacks unless handler access
     * serialization is enabled.
     */
    virtual void step();

    [[nodiscard]] ::Backend::IBackend& backend() noexcept;

protected:
    /**
     * @brief Subclass configuration hook invoked by configure().
     *
     * Subclasses override this method to read handler-specific keys, create their input/output
     * channels via the injected backend, and store direct handles to channels.
     * Subclasses do not need to call any base class configure methods.
     *
     * @param config Strongly-typed key-value configuration.
     * @return true If handler-specific configuration succeeded, false otherwise.
     */
    virtual bool onConfigure(const Config::Configuration& /*config*/)
    {
        return true;
    }

private:
    std::vector<std::unique_ptr<::Backend::IInputChannel>> m_inputChannels;
    std::vector<std::unique_ptr<::Backend::IOutputChannel>> m_outputChannels;
    ::Backend::IBackend& m_backend;
};

} // namespace Core::Handler
