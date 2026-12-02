#pragma once

#include "backend/IConfig.hpp"
#include "backend/channel/ChannelSendStatus.hpp"
#include "backend/channel/IInputChannel.hpp"
#include "backend/channel/IOutputChannel.hpp"
#include "common/memory/Borrow.hpp"
#include <cstddef>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Backend {

class IBackend;

/**
 * @brief Authoritative catalog and topology coordinator managing channel lifecycles and backpressure.
 *
 * Owned by IBackend. Provides direct channel binding (bindInput / bindOutput) and decoupled
 * topology routing (connect) for linking upstream ingress channels to downstream egress channels.
 */
class ChannelRegistry {
public:
    enum class UnboundFallbackPolicy {
        PauseAllInputs, ///< Safe default: throttle all ingress channels to prevent data loss.
        Ignore ///< Opt-out: unmapped channels do not trigger ingress throttling.
    };

    explicit ChannelRegistry(IBackend& backend, UnboundFallbackPolicy fallbackPolicy = UnboundFallbackPolicy::PauseAllInputs);
    ~ChannelRegistry();

    ChannelRegistry(const ChannelRegistry&) = delete;
    ChannelRegistry& operator=(const ChannelRegistry&) = delete;
    ChannelRegistry(ChannelRegistry&&) = delete;
    ChannelRegistry& operator=(ChannelRegistry&&) = delete;

    // --- Direct Channel Binding ---

    /**
     * @brief Creates and registers an input channel via the parent backend (or returns existing if already registered).
     */
    Common::Memory::Borrow<IInputChannel> bindInput(std::string_view name, const IConfig& config);
    Common::Memory::Borrow<IInputChannel> bindInputChannel(std::string_view name, const IConfig& config);
    std::optional<Common::Memory::Borrow<IInputChannel>> tryBindInputChannel(std::string_view name, const IConfig& config) noexcept;

    /**
     * @brief Creates and registers an output channel via the parent backend (or returns existing if already registered).
     */
    Common::Memory::Borrow<IOutputChannel> bindOutput(std::string_view name, const IConfig& config);
    Common::Memory::Borrow<IOutputChannel> bindOutputChannel(std::string_view name, const IConfig& config);
    std::optional<Common::Memory::Borrow<IOutputChannel>> tryBindOutputChannel(std::string_view name, const IConfig& config) noexcept;

    // --- Direct Channel Registration ---

    Common::Memory::Borrow<IInputChannel> registerInputChannel(std::unique_ptr<IInputChannel> channel);
    Common::Memory::Borrow<IOutputChannel> registerOutputChannel(std::unique_ptr<IOutputChannel> channel);

    // --- Decoupled Routing & Flow Connections ---

    /**
     * @brief Connects an upstream input channel to a downstream output channel for backpressure propagation.
     */
    void connect(std::string_view inputChannelName, std::string_view outputChannelName);
    void connect(const IInputChannel& inputChannel, const IOutputChannel& outputChannel);

    /**
     * @brief Connects multiple upstream input channels to a downstream output channel (Fan-In / Merge).
     */
    void connect(const std::vector<std::string>& inputChannelNames, std::string_view outputChannelName);
    void connect(std::initializer_list<std::string_view> inputChannelNames, std::string_view outputChannelName);
    void connect(const std::vector<Common::Memory::Borrow<IInputChannel>>& inputs, const IOutputChannel& output);

    /**
     * @brief Connects a single upstream input channel to multiple downstream output channels (Fan-Out / Split).
     */
    void connect(std::string_view inputChannelName, const std::vector<std::string>& outputChannelNames);
    void connect(std::string_view inputChannelName, std::initializer_list<std::string_view> outputChannelNames);
    void connect(const IInputChannel& input, const std::vector<Common::Memory::Borrow<IOutputChannel>>& outputs);

    // Legacy / low-level aliases
    void bindRoute(std::string_view inputChannelName, std::string_view outputChannelName);
    void bindRoutes(const std::vector<std::string>& inputChannelNames, std::string_view outputChannelName);

    // --- Channel Lookups & Queries ---

    [[nodiscard]] IInputChannel* findInputChannel(std::string_view name) const noexcept;
    [[nodiscard]] IOutputChannel* findOutputChannel(std::string_view name) const noexcept;

    [[nodiscard]] std::size_t inputChannelCount() const noexcept;
    [[nodiscard]] std::size_t outputChannelCount() const noexcept;

    template <typename Visitor>
    void forEachInputChannel(Visitor&& visitor) const
    {
        for (const auto& ch : m_inputChannels) {
            if (ch) {
                visitor(*ch);
            }
        }
    }

    template <typename Visitor>
    void forEachOutputChannel(Visitor&& visitor) const
    {
        for (const auto& ch : m_outputChannels) {
            if (ch) {
                visitor(*ch);
            }
        }
    }

    // --- Backpressure Coordination ---

    void onOutputWatermarkChanged(std::string_view outputChannelName, bool throttled);

    [[nodiscard]] bool isAnyIngressPaused() const noexcept;
    void pauseAllInputs() noexcept;
    void resumeAllInputs() noexcept;

    [[nodiscard]] UnboundFallbackPolicy fallbackPolicy() const noexcept { return m_fallbackPolicy; }
    void setFallbackPolicy(UnboundFallbackPolicy policy) noexcept { m_fallbackPolicy = policy; }

    [[nodiscard]] IBackend& backend() noexcept { return m_backend; }

private:
    IBackend& m_backend;
    UnboundFallbackPolicy m_fallbackPolicy;
    std::vector<std::unique_ptr<IInputChannel>> m_inputChannels;
    std::vector<std::unique_ptr<IOutputChannel>> m_outputChannels;
    std::unordered_map<std::string, std::vector<IInputChannel*>> m_routes;
    std::mutex m_backpressureMutex;
    std::unordered_map<IInputChannel*, std::unordered_set<std::string>> m_throttledOutputsByInput;
};

} // namespace Backend
