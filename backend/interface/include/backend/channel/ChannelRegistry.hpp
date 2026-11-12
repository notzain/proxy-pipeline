#pragma once

#include "backend/IConfig.hpp"
#include "backend/channel/ChannelSendStatus.hpp"
#include "backend/channel/IInputChannel.hpp"
#include "backend/channel/IOutputChannel.hpp"
#include "backend/channel/Route.hpp"
#include "common/memory/Borrow.hpp"
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Backend {

class IBackend;

/**
 * @brief Authoritative catalog and topology coordinator managing channel lifecycles and backpressure.
 *
 * Owned by IBackend. Provides direct channel binding, endpoint creation, and route mapping
 * linking upstream ingress channels to downstream egress channels.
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
    ChannelRegistry(ChannelRegistry&&) noexcept = default;
    ChannelRegistry& operator=(ChannelRegistry&&) = delete;

    // --- Direct Channel Binding ---

    /**
     * @brief Creates and registers an input channel via the parent backend.
     */
    Common::Memory::Borrow<IInputChannel> bindInput(std::string_view name, const IConfig& config);
    Common::Memory::Borrow<IInputChannel> bindInputChannel(std::string_view name, const IConfig& config);
    std::optional<Common::Memory::Borrow<IInputChannel>> tryBindInputChannel(std::string_view name, const IConfig& config) noexcept;

    /**
     * @brief Creates and registers an output channel via the parent backend.
     */
    Common::Memory::Borrow<IOutputChannel> bindOutput(std::string_view name, const IConfig& config);
    Common::Memory::Borrow<IOutputChannel> bindOutputChannel(std::string_view name, const IConfig& config);
    std::optional<Common::Memory::Borrow<IOutputChannel>> tryBindOutputChannel(std::string_view name, const IConfig& config) noexcept;

    // --- Route Creation ---

    /**
     * @brief Binds a defined route (from a Route struct or 1-to-1 names), creating channels if needed and wiring backpressure.
     * @return Cached Borrow to the primary output channel.
     * @throws std::logic_error If the route has no outputs specified.
     */
    Common::Memory::Borrow<IOutputChannel> createRoute(const Route& route, const IConfig& config);
    Common::Memory::Borrow<IOutputChannel> createRoute(std::string_view inputChannelName, std::string_view outputChannelName, const IConfig& config);

    /**
     * @brief Binds a defined route and returns all output channels (useful for fan-out / split routes).
     */
    std::vector<Common::Memory::Borrow<IOutputChannel>> createRoutes(const Route& route, const IConfig& config);

    // --- Direct Channel Registration ---

    Common::Memory::Borrow<IInputChannel> registerInputChannel(std::unique_ptr<IInputChannel> channel);
    Common::Memory::Borrow<IOutputChannel> registerOutputChannel(std::unique_ptr<IOutputChannel> channel);

    // --- Low-Level Route Bindings ---

    /**
     * @brief Explicitly binds an upstream input channel to a downstream output channel.
     */
    void bindRoute(std::string_view inputChannelName, std::string_view outputChannelName);

    /**
     * @brief Binds multiple upstream input channels to a downstream output channel (e.g. Merge).
     */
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
};

} // namespace Backend
