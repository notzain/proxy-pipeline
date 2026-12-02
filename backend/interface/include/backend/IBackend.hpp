#pragma once

#include "backend/IConfig.hpp"
#include "backend/IMessageObserver.hpp"
#include "backend/channel/ChannelRegistry.hpp"
#include "backend/channel/IInputChannel.hpp"
#include "backend/channel/IOutputChannel.hpp"
#include "common/memory/BufferPool.hpp"
#include "common/memory/ObserverPtr.hpp"
#include <cstddef>
#include <memory>
#include <string_view>

namespace Backend {

/**
 * @brief Interface representing a message transport backend.
 *
 * Backends are responsible for configuring transport settings via an abstract
 * IConfig store and creating typed input and output channels.
 */
class IBackend {
public:
    IBackend();
    virtual ~IBackend();

    IBackend(const IBackend&) = delete;
    IBackend& operator=(const IBackend&) = delete;
    IBackend(IBackend&&) = delete;
    IBackend& operator=(IBackend&&) = delete;

    /**
     * @brief Configures the backend instance using an abstract IConfig store.
     *
     * @param config Strongly-typed key-value configuration.
     */
    virtual void configure(const IConfig& config) = 0;

    /**
     * @brief Creates an input channel for message ingestion.
     *
     * @param name Name or identifier of the channel (used to resolve config keys).
     * @param config Strongly-typed key-value configuration store.
     * @return std::unique_ptr<IInputChannel> Created input channel, or nullptr on failure.
     */
    virtual std::unique_ptr<IInputChannel> createInputChannel(std::string_view name, const IConfig& config) = 0;

    /**
     * @brief Creates an output channel for message transmission.
     *
     * @param name Name or identifier of the channel (used to resolve config keys).
     * @param config Strongly-typed key-value configuration store.
     * @return std::unique_ptr<IOutputChannel> Created output channel, or nullptr on failure.
     */
    virtual std::unique_ptr<IOutputChannel> createOutputChannel(std::string_view name, const IConfig& config) = 0;

    /**
     * @brief Returns an optional message/lifecycle observer (e.g., for simulation tracing).
     *
     * Production backends inherit the default `nullptr` implementation.
     */
    [[nodiscard]] virtual Common::Memory::ObserverPtr<IMessageObserver> messageObserver() noexcept;

    /**
     * @brief Accesses the authoritative ChannelRegistry owned by this backend.
     */
    [[nodiscard]] ChannelRegistry& channels() noexcept;
    [[nodiscard]] const ChannelRegistry& channels() const noexcept;

    /**
     * @brief Injects a custom BufferPool into this backend.
     */
    void setBufferPool(std::shared_ptr<Common::Memory::BufferPool> pool) noexcept;

    /**
     * @brief Returns the shared BufferPool bound to this backend (lazily allocated on first call).
     */
    [[nodiscard]] std::shared_ptr<Common::Memory::BufferPool> bufferPool() const;

private:
    mutable std::shared_ptr<Common::Memory::BufferPool> m_bufferPool;
    std::unique_ptr<ChannelRegistry> m_channelRegistry;
};

/**
 * @brief Factory function implemented by whichever concrete backend library is linked.
 *
 * This allows handlers and executables to instantiate the configured backend
 * purely through link-time resolution without compile-time knowledge of concrete classes.
 *
 * @return std::unique_ptr<IBackend> The instantiated backend implementation.
 */
std::unique_ptr<IBackend> createBackend();

} // namespace Backend
