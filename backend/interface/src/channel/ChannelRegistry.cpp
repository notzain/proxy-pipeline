#include "backend/channel/ChannelRegistry.hpp"
#include "backend/IBackend.hpp"
#include "backend/channel/IInputChannel.hpp"
#include "backend/channel/IOutputChannel.hpp"
#include <algorithm>
#include <stdexcept>

namespace Backend {

ChannelRegistry::ChannelRegistry(IBackend& backend, UnboundFallbackPolicy fallbackPolicy)
    : m_backend(backend)
    , m_fallbackPolicy(fallbackPolicy)
{
}

ChannelRegistry::~ChannelRegistry() = default;

Common::Memory::Borrow<IInputChannel> ChannelRegistry::bindInput(std::string_view name, const IConfig& config)
{
    return bindInputChannel(name, config);
}

Common::Memory::Borrow<IInputChannel> ChannelRegistry::bindInputChannel(std::string_view name, const IConfig& config)
{
    auto channel = m_backend.createInputChannel(name, config);
    if (!channel) {
        throw std::runtime_error(std::string("Failed to create input channel: ") + std::string(name));
    }
    return registerInputChannel(std::move(channel));
}

std::optional<Common::Memory::Borrow<IInputChannel>> ChannelRegistry::tryBindInputChannel(std::string_view name, const IConfig& config) noexcept
{
    try {
        auto channel = m_backend.createInputChannel(name, config);
        if (!channel) {
            return std::nullopt;
        }
        return registerInputChannel(std::move(channel));
    } catch (...) {
        return std::nullopt;
    }
}

Common::Memory::Borrow<IOutputChannel> ChannelRegistry::bindOutput(std::string_view name, const IConfig& config)
{
    return bindOutputChannel(name, config);
}

Common::Memory::Borrow<IOutputChannel> ChannelRegistry::bindOutputChannel(std::string_view name, const IConfig& config)
{
    auto channel = m_backend.createOutputChannel(name, config);
    if (!channel) {
        throw std::runtime_error(std::string("Failed to create output channel: ") + std::string(name));
    }
    return registerOutputChannel(std::move(channel));
}

std::optional<Common::Memory::Borrow<IOutputChannel>> ChannelRegistry::tryBindOutputChannel(std::string_view name, const IConfig& config) noexcept
{
    try {
        auto channel = m_backend.createOutputChannel(name, config);
        if (!channel) {
            return std::nullopt;
        }
        return registerOutputChannel(std::move(channel));
    } catch (...) {
        return std::nullopt;
    }
}

Common::Memory::Borrow<IOutputChannel> ChannelRegistry::createRoute(const Route& route, const IConfig& config)
{
    for (const auto& inName : route.inputs) {
        if (!findInputChannel(inName)) {
            bindInputChannel(inName, config);
        }
    }

    if (route.outputs.empty()) {
        throw std::logic_error("ChannelRegistry::createRoute called on a route without outputs");
    }

    const auto& outName = route.outputs.front();
    auto outBorrow = findOutputChannel(outName)
        ? Common::Memory::Borrow<IOutputChannel>(*findOutputChannel(outName))
        : bindOutputChannel(outName, config);

    for (const auto& inName : route.inputs) {
        bindRoute(inName, outName);
    }

    return outBorrow;
}

Common::Memory::Borrow<IOutputChannel> ChannelRegistry::createRoute(std::string_view inputChannelName, std::string_view outputChannelName, const IConfig& config)
{
    return createRoute(Route { { std::string(inputChannelName) }, { std::string(outputChannelName) } }, config);
}

std::vector<Common::Memory::Borrow<IOutputChannel>> ChannelRegistry::createRoutes(const Route& route, const IConfig& config)
{
    for (const auto& inName : route.inputs) {
        if (!findInputChannel(inName)) {
            bindInputChannel(inName, config);
        }
    }

    std::vector<Common::Memory::Borrow<IOutputChannel>> results;
    results.reserve(route.outputs.size());

    for (const auto& outName : route.outputs) {
        auto outBorrow = findOutputChannel(outName)
            ? Common::Memory::Borrow<IOutputChannel>(*findOutputChannel(outName))
            : bindOutputChannel(outName, config);

        for (const auto& inName : route.inputs) {
            bindRoute(inName, outName);
        }
        results.push_back(outBorrow);
    }

    return results;
}

Common::Memory::Borrow<IInputChannel> ChannelRegistry::registerInputChannel(std::unique_ptr<IInputChannel> channel)
{
    if (!channel) {
        throw std::invalid_argument("ChannelRegistry::registerInputChannel: channel is null");
    }
    auto borrow = Common::Memory::Borrow<IInputChannel>(*channel);
    m_inputChannels.push_back(std::move(channel));
    return borrow;
}

Common::Memory::Borrow<IOutputChannel> ChannelRegistry::registerOutputChannel(std::unique_ptr<IOutputChannel> channel)
{
    if (!channel) {
        throw std::invalid_argument("ChannelRegistry::registerOutputChannel: channel is null");
    }
    std::string chName(channel->name());
    channel->setBackpressureListener([this, chName](bool throttled) {
        onOutputWatermarkChanged(chName, throttled);
    });
    auto borrow = Common::Memory::Borrow<IOutputChannel>(*channel);
    m_outputChannels.push_back(std::move(channel));
    return borrow;
}

void ChannelRegistry::bindRoute(std::string_view inputChannelName, std::string_view outputChannelName)
{
    auto* inCh = findInputChannel(inputChannelName);
    if (!inCh) {
        throw std::invalid_argument(std::string("ChannelRegistry::bindRoute: Input channel '") + std::string(inputChannelName) + "' not found");
    }

    auto* outCh = findOutputChannel(outputChannelName);
    if (!outCh) {
        throw std::invalid_argument(std::string("ChannelRegistry::bindRoute: Output channel '") + std::string(outputChannelName) + "' not found");
    }

    auto& routes = m_routes[std::string(outputChannelName)];
    if (std::find(routes.begin(), routes.end(), inCh) == routes.end()) {
        routes.push_back(inCh);
    }
}

void ChannelRegistry::bindRoutes(const std::vector<std::string>& inputChannelNames, std::string_view outputChannelName)
{
    for (const auto& inName : inputChannelNames) {
        bindRoute(inName, outputChannelName);
    }
}

IInputChannel* ChannelRegistry::findInputChannel(std::string_view name) const noexcept
{
    for (const auto& ch : m_inputChannels) {
        if (ch && ch->name() == name) {
            return ch.get();
        }
    }
    return nullptr;
}

IOutputChannel* ChannelRegistry::findOutputChannel(std::string_view name) const noexcept
{
    for (const auto& ch : m_outputChannels) {
        if (ch && ch->name() == name) {
            return ch.get();
        }
    }
    return nullptr;
}

std::size_t ChannelRegistry::inputChannelCount() const noexcept
{
    return m_inputChannels.size();
}

std::size_t ChannelRegistry::outputChannelCount() const noexcept
{
    return m_outputChannels.size();
}

void ChannelRegistry::onOutputWatermarkChanged(std::string_view outputChannelName, bool throttled)
{
    auto it = m_routes.find(std::string(outputChannelName));
    if (it != m_routes.end() && !it->second.empty()) {
        for (auto* inCh : it->second) {
            if (inCh) {
                if (throttled) {
                    inCh->pauseIngress();
                } else {
                    inCh->resumeIngress();
                }
            }
        }
        return;
    }

    if (m_fallbackPolicy == UnboundFallbackPolicy::PauseAllInputs) {
        if (throttled) {
            pauseAllInputs();
        } else {
            resumeAllInputs();
        }
    }
}

bool ChannelRegistry::isAnyIngressPaused() const noexcept
{
    for (const auto& ch : m_inputChannels) {
        if (ch && ch->isIngressPaused()) {
            return true;
        }
    }
    return false;
}

void ChannelRegistry::pauseAllInputs() noexcept
{
    for (auto& ch : m_inputChannels) {
        if (ch) {
            ch->pauseIngress();
        }
    }
}

void ChannelRegistry::resumeAllInputs() noexcept
{
    for (auto& ch : m_inputChannels) {
        if (ch) {
            ch->resumeIngress();
        }
    }
}

} // namespace Backend
