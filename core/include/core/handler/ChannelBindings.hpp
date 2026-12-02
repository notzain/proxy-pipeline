#pragma once

#include "backend/channel/IInputChannel.hpp"
#include "backend/channel/IOutputChannel.hpp"
#include "common/memory/ObserverPtr.hpp"
#include <cstddef>
#include <limits>
#include <vector>

namespace Backend {
class IBackend;
} // namespace Backend

namespace Core::Config {
class Configuration;
} // namespace Core::Config

namespace Core::Handler {

/**
 * @brief Declarative input/output channel cardinality specification for handler composition.
 *
 * Replaces the 5 topological base classes (`PipelineHandler`, `SourceHandler`, `SinkHandler`,
 * `FanInHandler`, `FanOutHandler`) with a lightweight value object passed to `IHandler`.
 */
struct TopologySpec {
    std::size_t minInputs { 0 };
    std::size_t maxInputs { std::numeric_limits<std::size_t>::max() };
    std::size_t minOutputs { 0 };
    std::size_t maxOutputs { std::numeric_limits<std::size_t>::max() };

    /**
     * @brief 1-to-1 pipeline topology (exactly 1 input, 1 output).
     */
    [[nodiscard]] static constexpr TopologySpec pipeline() noexcept
    {
        return { 1, 1, 1, 1 };
    }

    /**
     * @brief Source / generator topology (0 inputs, 1 output).
     */
    [[nodiscard]] static constexpr TopologySpec source() noexcept
    {
        return { 0, 0, 1, 1 };
    }

    /**
     * @brief Sink / consumer topology (1 input, 0 outputs).
     */
    [[nodiscard]] static constexpr TopologySpec sink() noexcept
    {
        return { 1, 1, 0, 0 };
    }

    /**
     * @brief Fan-in / merge topology (>= 1 inputs, 1 output).
     */
    [[nodiscard]] static constexpr TopologySpec fanIn() noexcept
    {
        return { 1, std::numeric_limits<std::size_t>::max(), 1, 1 };
    }

    /**
     * @brief Fan-out / split topology (1 input, >= 1 outputs).
     */
    [[nodiscard]] static constexpr TopologySpec fanOut() noexcept
    {
        return { 1, 1, 1, std::numeric_limits<std::size_t>::max() };
    }

    /**
     * @brief Custom cardinality bounds.
     */
    [[nodiscard]] static constexpr TopologySpec custom(
        std::size_t minIn = 0,
        std::size_t maxIn = std::numeric_limits<std::size_t>::max(),
        std::size_t minOut = 0,
        std::size_t maxOut = std::numeric_limits<std::size_t>::max()) noexcept
    {
        return { minIn, maxIn, minOut, maxOut };
    }
};

/**
 * @brief Composable channel binder that validates topology cardinality, binds backend channels,
 *        wires backpressure connections, and provides non-owning channel accessors.
 */
class ChannelBindings {
public:
    ChannelBindings() noexcept = default;

    /**
     * @brief Reads `input_channels` and `output_channels` from @p config, validates their counts
     *        against @p spec, binds all channels on @p backend, and connects every input to every
     *        output for backpressure propagation.
     */
    bool bind(
        ::Backend::IBackend& backend,
        const Config::Configuration& config,
        const TopologySpec& spec);

    /**
     * @brief Returns the primary bound input channel (requires `hasInputChannel()`).
     */
    [[nodiscard]] ::Backend::IInputChannel& inputChannel() noexcept;

    /**
     * @brief Returns the primary bound output channel (requires `hasOutputChannel()`).
     */
    [[nodiscard]] ::Backend::IOutputChannel& outputChannel() noexcept;

    /**
     * @brief Returns true if at least one input channel is bound.
     */
    [[nodiscard]] bool hasInputChannel() const noexcept;

    /**
     * @brief Returns true if at least one output channel is bound.
     */
    [[nodiscard]] bool hasOutputChannel() const noexcept;

    /**
     * @brief Returns all bound input channels in configuration order.
     */
    [[nodiscard]] const std::vector<Common::Memory::ObserverPtr<::Backend::IInputChannel>>& inputChannels() const noexcept;

    /**
     * @brief Returns all bound output channels in configuration order.
     */
    [[nodiscard]] const std::vector<Common::Memory::ObserverPtr<::Backend::IOutputChannel>>& outputChannels() const noexcept;

    /**
     * @brief Manually sets or overrides the primary input channel (e.g. for unit tests).
     */
    void setInputChannel(Common::Memory::ObserverPtr<::Backend::IInputChannel> channel) noexcept;

    /**
     * @brief Manually sets or overrides the primary output channel (e.g. for unit tests).
     */
    void setOutputChannel(Common::Memory::ObserverPtr<::Backend::IOutputChannel> channel) noexcept;

private:
    std::vector<Common::Memory::ObserverPtr<::Backend::IInputChannel>> m_inputs;
    std::vector<Common::Memory::ObserverPtr<::Backend::IOutputChannel>> m_outputs;
};

} // namespace Core::Handler
