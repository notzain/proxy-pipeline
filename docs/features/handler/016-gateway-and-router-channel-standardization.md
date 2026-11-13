# 016 - Gateway and Route Handler Channel Standardization

## Overview & Problem Statement
Historically, `UdpEgressHandler` and `UdpIngressHandler` inherited directly from `Core::Handler::IHandler` and manually handled their own channel lookups in `onConfigure` using legacy keys (`egress.input_channel` and `ingress.output_channel`). Similarly, `RouteHandler` had a dedicated `route.input_channel` configuration item rather than participating in the standard `input_channels` collection parsed by `ChannelExtraction`.

In accordance with our architectural cleanups and the elimination of legacy fallbacks in alpha development:
1. `UdpEgressHandler` is topologically a **sink** handler (1 input channel from the internal pipeline, 0 internal output channels, forwarding externally to a UDP socket). It must inherit `Core::Handler::SinkHandler`.
2. `UdpIngressHandler` is topologically a **source** handler (0 internal input channels from the pipeline, 1 internal output channel into the pipeline, receiving externally via UDP socket). It must inherit `Core::Handler::SourceHandler`.
3. `RouteHandler` receives messages from an input channel and dynamically evaluates rules to forward or reject messages across arbitrary output channels. Its input channel must be configured through the standardized `input_channels` key (validated to exactly 1 channel) via `Detail::extractChannels`.

## Architecture & How It Works

```mermaid
flowchart LR
    subgraph External["External Network"]
        Client[External UDP Client]
        Dest[External UDP Target]
    end

    subgraph Handlers["Pipeline Handlers"]
        Ingress["UdpIngressHandler (SourceHandler)"]
        Router["RouteHandler (IHandler + extractChannels)"]
        Egress["UdpEgressHandler (SinkHandler)"]
    end

    Client -- UDP Datagram --> Ingress
    Ingress -- output_channels[0] --> Router
    Router -- input_channels[0] --> Router
    Router -- "Forward Rule (target)" --> Egress
    Egress -- input_channels[0] --> Egress
    Egress -- UDP Send --> Dest
```

### Channel Management & Extraction
- **`Configuration::set(std::string key, std::vector<std::string> values)`**:
  - Added native string array support to `Configuration`, directly constructing `Core::Serialization::Ir::ArrayType` values.
  - Guarantees tests and programmatic configurations create identical IR data structures as production JSON/TOML parsers.
- **Direct `Config::getOr<std::vector<std::string>>` Usage**:
  - Eliminated redundant `extractChannels` helper function entirely.
  - Topological base handlers (`PipelineHandler`, `SinkHandler`, `SourceHandler`, `FanInHandler`, `FanOutHandler`) and `RouteHandler` extract channel lists directly using standard `Core::Config::getOr<std::vector<std::string>>(config, "...", {})`.
- **`UdpEgressHandler`**:
  - Inherits `Core::Handler::SinkHandler`.
  - Base class automatically validates and binds `input_channels` (exactly 1 channel).
  - Derived handler accesses channel name via `inputChannel().name()`.
- **`UdpIngressHandler`**:
  - Inherits `Core::Handler::SourceHandler`.
  - Base class automatically validates and binds `output_channels` (exactly 1 channel).
  - Derived handler binds the route from the internal UDP receiver directly to `outputChannel().name()`, and uses `outputChannel().send(...)`.
- **`RouteHandler`**:
  - Uses `extractChannels(config, "input_channels")`.
  - Rejects configuration if `input_channels.size() != 1`.
  - Eliminates `route.input_channel` configuration item.

## Changes Made
- `handler/udp_egress_handler/`:
  - `UdpEgressConfig.hpp`: Removed `inputChannel` config item.
  - `UdpEgressHandler.hpp`: Changed base class to `Core::Handler::SinkHandler`.
  - `UdpEgressHandler.cpp`: Removed manual channel lookup and binding from `onConfigure`; uses `inputChannel().name()`.
- `handler/udp_ingress_handler/`:
  - `UdpIngressHandler.hpp`: Changed base class to `Core::Handler::SourceHandler`. Removed private `m_outputChannel`.
  - `UdpIngressHandler.cpp`: Removed manual `bindOutputChannel` lookup in `onConfigure`; routes internal UDP listener directly to `outputChannel().name()`.
- `handler/route_handler/`:
  - `RouteConfig.hpp`: Removed `inputChannel` from `RouteHandlerConfig`.
  - `RouteHandler.cpp`: Extracted single input channel from `input_channels` using `Core::Config::getOr<std::vector<std::string>>`.
- `core/`: Added `Configuration::set(..., std::vector<std::string>)` and removed `extractChannels` / `ChannelExtraction.*`.
- `test/`:
  - Updated `TestUdpIngress.cpp` and `TestRouteHandler.cpp` to use `input_channels.0` / `output_channels.0` and invoke `configure(config)`.

## Verification Checklist
- [x] Refactored `UdpEgressHandler` to inherit `SinkHandler`.
- [x] Refactored `UdpIngressHandler` to inherit `SourceHandler`.
- [x] Updated `RouteHandler` to standardize `input_channels` extraction via `extractChannels`.
- [x] Updated all related unit tests.
- [x] Ran full Catch2 test suite (138 test cases, 122,397 assertions passing).
- [x] Ran full Python test suite (39 tests passing).
- [x] Verified `clang-format` compliance across all modified files.
