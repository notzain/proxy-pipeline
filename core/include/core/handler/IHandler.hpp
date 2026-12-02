#pragma once

#include "backend/channel/ChannelRegistry.hpp"
#include "backend/channel/IInputChannel.hpp"
#include "backend/channel/IOutputChannel.hpp"
#include "backend/memory/Lease.hpp"
#include "common/compat/Span.hpp"
#include "common/memory/Borrow.hpp"
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string_view>
#include <type_traits>
#include <vector>

#include "backend/IBackend.hpp"
#include "backend/message/MessageResult.hpp"
#include "common/types/Result.hpp"
#include "core/handler/ChannelBindings.hpp"
#include "core/handler/HandlerTraits.hpp"
#include "core/handler/StepAction.hpp"

namespace Backend {
class IConfig;
class IngressFrame;
class MessageView;
} // namespace Backend

namespace Core::Config {
class Configuration;
} // namespace Core::Config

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
     * @brief Constructs a handler with its transport backend (manual channel binding).
     *
     * @param backend Backend used to create channels and report message results.
     */
    explicit IHandler(::Backend::IBackend& backend) noexcept;

    /**
     * @brief Constructs a handler with declarative channel topology bindings.
     *
     * @param backend Backend used to create channels and report message results.
     * @param topology Input/output channel cardinality constraints validated during configure().
     */
    IHandler(::Backend::IBackend& backend, TopologySpec topology) noexcept;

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

    // --- Ingress Channel Iteration ---

    /**
     * @brief Visits registered input channels without exposing their ownership storage.
     *
     * @param visitor Callable receiving each input channel.
     */
    template <typename Visitor,
        std::enable_if_t<std::is_invocable_v<Visitor&, ::Backend::IInputChannel&>, int> = 0>
    void forEachInputChannel(Visitor&& visitor) const
    {
        m_backend.channels().forEachInputChannel(std::forward<Visitor>(visitor));
    }

    /**
     * @brief Gets the number of registered input channels.
     */
    [[nodiscard]] std::size_t inputChannelCount() const noexcept;

    // --- Ingress Callbacks & Batching ---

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
     * @param channelName Name of the channel that received the messages.
     * @param messages Non-owning views of the received messages.
     */
    void processBatch(
        std::string_view channelName,
        Common::Compat::span<const Backend::MessageView> messages);

    /**
     * @brief Dispatches a validated batch of `IngressFrame`s to the handler and settles every frame.
     *
     * After the handler returns, every frame at `validIndices[k]` is settled from its result:
     * `Dropped` settles `Reject`; `Forwarded` and `Consumed` settle `Ack`. If the handler throws,
     * frames remain unsettled and are released upon destruction/reset.
     *
     * @param channelName Name of the channel that received the messages.
     * @param frames Raw ingress frame descriptors.
     * @param validIndices Indices into `frames` corresponding 1:1 with `messages`.
     * @param messages Validated non-owning views of the received messages.
     */
    void processFrames(
        std::string_view channelName,
        Common::Compat::span<const Backend::IngressFrame> frames,
        Common::Compat::span<const std::size_t> validIndices,
        Common::Compat::span<const Backend::MessageView> messages);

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
    [[nodiscard]] virtual HandlerProtocol protocol() const noexcept { return Protocols::None; }

    // --- Periodic Processing Hook ---

    /**
     * @brief Periodic step callback executed by the handler's execution strategy.
     *
     * Handlers that need to perform background work, periodic sending, etc., can override this
     * and return a `StepAction` (`RepeatNow`, `RepeatAfter`, `RepeatEvery`, or `RepeatNever`)
     * controlling when `step()` should next be invoked. Defaults to `RepeatNever`.
     *
     * In parallel execution models this may overlap message callbacks unless handler access
     * serialization is enabled.
     */
    virtual StepAction step();

    [[nodiscard]] ::Backend::IBackend& backend() noexcept;

    /// @name Bound channel accessors (populated when configured with a `TopologySpec`)
    /// @{
    [[nodiscard]] ChannelBindings& channels() noexcept { return m_channels; }
    [[nodiscard]] const ChannelBindings& channels() const noexcept { return m_channels; }
    [[nodiscard]] ::Backend::IInputChannel& inputChannel() noexcept { return m_channels.inputChannel(); }
    [[nodiscard]] ::Backend::IOutputChannel& outputChannel() noexcept { return m_channels.outputChannel(); }
    [[nodiscard]] bool hasInputChannel() const noexcept { return m_channels.hasInputChannel(); }
    [[nodiscard]] bool hasOutputChannel() const noexcept { return m_channels.hasOutputChannel(); }
    [[nodiscard]] const std::vector<Common::Memory::ObserverPtr<::Backend::IInputChannel>>& inputChannels() const noexcept
    {
        return m_channels.inputChannels();
    }
    [[nodiscard]] const std::vector<Common::Memory::ObserverPtr<::Backend::IOutputChannel>>& outputChannels() const noexcept
    {
        return m_channels.outputChannels();
    }
    void setInputChannel(Common::Memory::ObserverPtr<::Backend::IInputChannel> channel) noexcept
    {
        m_channels.setInputChannel(channel);
    }
    void setOutputChannel(Common::Memory::ObserverPtr<::Backend::IOutputChannel> channel) noexcept
    {
        m_channels.setOutputChannel(channel);
    }
    /// @}

    /**
     * @brief Returns the bound rejection / DLQ output channel, if configured.
     */
    [[nodiscard]] Common::Memory::ObserverPtr<::Backend::IOutputChannel> rejectChannel() const noexcept
    {
        return m_rejectChannel;
    }

    /**
     * @brief Manually sets or overrides the rejection / DLQ channel.
     */
    void setRejectChannel(Common::Memory::ObserverPtr<::Backend::IOutputChannel> channel) noexcept
    {
        m_rejectChannel = channel;
    }

protected:
    /**
     * @brief Transmits @p message through @p channel and returns `Forwarded` or `Dropped(503)` explicitly,
     *        allowing callers to inspect the failure (e.g. for custom logging) without misreporting `MessageResult`.
     */
    [[nodiscard]] static Common::Types::Result<::Backend::Forwarded, ::Backend::Dropped> tryForwardTo(
        ::Backend::IOutputChannel& channel,
        const ::Backend::MessageView& message);

    /**
     * @brief Transmits @p message through @p channel and returns the corresponding MessageResult.
     *
     * Eliminates manual error-checking boilerplate in handler callbacks: returns
     * `Backend::Forwarded { .channel = channel.name() }` when `channel.send(message)` succeeds,
     * or `Backend::Dropped { .reason = "Egress output channel send failure", .errorCode = 503 }`
     * when the send fails.
     */
    [[nodiscard]] static ::Backend::MessageResult forwardTo(
        ::Backend::IOutputChannel& channel,
        const ::Backend::MessageView& message);

    /**
     * @brief Transmits a subset of batch messages (identified by @p batchIndices into @p messages)
     *        through @p channel via vectorized `sendBatch()` and populates @p outResults for each index.
     *
     * Messages accepted by `sendBatch()` are marked `Backend::Forwarded { .channel = channel.name() }`;
     * any trailing messages not sent due to backpressure or transport failure are marked
     * `Backend::Dropped { .reason = "Egress output channel send failure", .errorCode = 503 }`.
     */
    static void forwardSelectedBatchTo(
        ::Backend::IOutputChannel& channel,
        Common::Compat::span<const ::Backend::MessageView> messages,
        Common::Compat::span<const std::size_t> selectedIndices,
        Common::Compat::span<::Backend::MessageResult> outResults);

    /**
     * @brief Transmits an entire batch of @p messages through @p channel via vectorized `sendBatch()`,
     *        populates @p outResults (`Forwarded` for sent items, `Dropped(503)` for any unsent tail),
     *        and returns the number of messages actually forwarded.
     */
    static std::size_t forwardBatchTo(
        ::Backend::IOutputChannel& channel,
        Common::Compat::span<const ::Backend::MessageView> messages,
        Common::Compat::span<::Backend::MessageResult> outResults);

    /**
     * @brief Channel binding hook invoked during configure().
     *
     * When the handler was constructed with a `TopologySpec`, binds `input_channels` and
     * `output_channels` automatically via `ChannelBindings`. Otherwise returns true.
     *
     * @param config Strongly-typed key-value configuration.
     * @return true If channel configuration succeeded, false otherwise.
     */
    virtual bool configureChannels(const Config::Configuration& config);

    /**
     * @brief Subclass configuration hook invoked by configure() after channel binding.
     *
     * Subclasses override this method to read handler-specific keys and initialize logic.
     *
     * @param config Strongly-typed key-value configuration.
     * @return true If handler-specific configuration succeeded, false otherwise.
     */
    virtual bool onConfigure(const Config::Configuration& /*config*/)
    {
        return true;
    }

private:
    ::Backend::IBackend& m_backend;
    TopologySpec m_topology { };
    bool m_autoBindChannels { false };
    ChannelBindings m_channels;
    Common::Memory::ObserverPtr<::Backend::IOutputChannel> m_rejectChannel;
};

} // namespace Core::Handler
