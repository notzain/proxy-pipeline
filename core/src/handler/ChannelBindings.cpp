#include "core/handler/ChannelBindings.hpp"
#include "backend/IBackend.hpp"
#include "core/config/Configuration.hpp"
#include "log/Log.hpp"
#include <stdexcept>
#include <string>

namespace Core::Handler {

bool ChannelBindings::bind(
    ::Backend::IBackend& backend,
    const Config::Configuration& config,
    const TopologySpec& spec)
{
    const auto inNames = config.getOr<std::vector<std::string>>("input_channels", { });
    if (inNames.size() < spec.minInputs || inNames.size() > spec.maxInputs) {
        PROXY_LOG_ERROR(
            "Invalid 'input_channels' count: found {}, expected between {} and {}",
            inNames.size(),
            spec.minInputs,
            spec.maxInputs);
        return false;
    }

    const auto outNames = config.getOr<std::vector<std::string>>("output_channels", { });
    if (outNames.size() < spec.minOutputs || outNames.size() > spec.maxOutputs) {
        PROXY_LOG_ERROR(
            "Invalid 'output_channels' count: found {}, expected between {} and {}",
            outNames.size(),
            spec.minOutputs,
            spec.maxOutputs);
        return false;
    }

    m_inputs.clear();
    m_outputs.clear();
    m_inputs.reserve(inNames.size());
    m_outputs.reserve(outNames.size());

    try {
        for (const auto& inName : inNames) {
            auto inBorrow = backend.channels().bindInput(inName, config);
            m_inputs.emplace_back(&inBorrow.get());
        }
        for (const auto& outName : outNames) {
            auto outBorrow = backend.channels().bindOutput(outName, config);
            m_outputs.emplace_back(&outBorrow.get());
        }
        for (const auto& inName : inNames) {
            for (const auto& outName : outNames) {
                backend.channels().connect(inName, outName);
            }
        }
    } catch (const std::exception& e) {
        m_inputs.clear();
        m_outputs.clear();
        PROXY_LOG_ERROR("Failed to bind handler channels: {}", e.what());
        return false;
    }

    return true;
}

::Backend::IInputChannel& ChannelBindings::inputChannel() noexcept
{
    return *m_inputs.front();
}

::Backend::IOutputChannel& ChannelBindings::outputChannel() noexcept
{
    return *m_outputs.front();
}

bool ChannelBindings::hasInputChannel() const noexcept
{
    return !m_inputs.empty() && m_inputs.front() != nullptr;
}

bool ChannelBindings::hasOutputChannel() const noexcept
{
    return !m_outputs.empty() && m_outputs.front() != nullptr;
}

const std::vector<Common::Memory::ObserverPtr<::Backend::IInputChannel>>& ChannelBindings::inputChannels() const noexcept
{
    return m_inputs;
}

const std::vector<Common::Memory::ObserverPtr<::Backend::IOutputChannel>>& ChannelBindings::outputChannels() const noexcept
{
    return m_outputs;
}

void ChannelBindings::setInputChannel(Common::Memory::ObserverPtr<::Backend::IInputChannel> channel) noexcept
{
    if (!channel) {
        m_inputs.clear();
        return;
    }
    if (m_inputs.empty()) {
        m_inputs.push_back(channel);
    } else {
        m_inputs.front() = channel;
    }
}

void ChannelBindings::setOutputChannel(Common::Memory::ObserverPtr<::Backend::IOutputChannel> channel) noexcept
{
    if (!channel) {
        m_outputs.clear();
        return;
    }
    if (m_outputs.empty()) {
        m_outputs.push_back(channel);
    } else {
        m_outputs.front() = channel;
    }
}

} // namespace Core::Handler
