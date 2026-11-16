# Running Issues & Tactical Workarounds Log

This document tracks active issues, friction points, design tensions, and temporary tactical workarounds ("hacks") implemented during development. It serves as a backlog of technical debt and architectural improvements to replace with permanent solutions.

---

## Active Issues & Workarounds

### 1. Studio Binary & Preset Resolution (Current Hack)
- **Problem**: `proxyctl run` strictly requires `--preset` (`-p`) or `--bin-dir` (`-B`). However, the Studio Web UI (Portal landing page at `/` and Builder at `/builder/`) had no mechanism for the user to choose a build preset, nor did `proxyctl studio` forward preset/bin-dir arguments to the underlying `frontend_runner.py` and child `proxyctl run` invocations.
- **Current Tactical Workaround (Hack)**:
  - Force `proxyctl studio` CLI to require/accept `--bin-dir` (`-B`) and `--preset` (`-p`).
  - Pass the resolved binary directory or preset directly into `frontend_runner.py` as default execution context.
  - In `frontend_runner.py`, pass `--bin-dir` / `--preset` down when spawning `proxyctl run` processes.
- **Long-Term Target Architecture**:
  - **Version-Driven Auto-Resolution**: When handlers support version keys in chain configurations (see `012-handler-definition-discovery-and-versioning-across-decoupled-repositories.md`), `proxyctl` should automatically locate and run the appropriate handler binary from the Conan 2 package cache or local builds based on the requested version without requiring manual bin-dir pathing.
  - **Studio UI File/Preset Picker**: Add a dynamic build preset / binary directory selector or file picker directly in the Web UI control deck so users can switch between build targets on the fly.

---

### 2. Schema Discovery in Decoupled / Monorepo Transitions
- **Problem**: `proxyctl validate` must check configuration options against handler schemas without requiring binaries to be compiled. Currently, it scans `handler/*/handler.schema.json` via local monorepo path assumptions.
- **Current State**: Works well in-tree, but fails if `proxyctl` is extracted to an independent repository or if third-party handlers are imported.
- **Long-Term Target Architecture**:
  - Implement Tier 3 discovery: querying Conan 2 package metadata (`conan cache path <handler>/<version>`) to read `res/handler.schema.json`.

---

### 3. Trace Assertions Backend Requirement (Resolved)
- **Problem**: When running trace assertions (`--assert-trace`), chains originally configured with `backend = "shm"` or `backend = "socket"` failed trace diffs because live transports produce different timing, thread IDs, and memory addresses compared to the deterministic simulator.
- **Resolution**:
  - Formalized backend trace capability contracts in `tools/proxy_runner/contracts.py`:
    - `sim` declares `DETERMINISTIC_REPLAY`, supporting lock-step stepping, PCAP injection, and golden trace assertions.
    - Live transports (`shm`, `file`, `socket`, `uds`) declare `LIVE_TELEMETRY_ONLY`.
  - In `proxyctl run`, if trace assertions or PCAP replays are requested without an explicit backend override, the CLI defaults to the deterministic `sim` contract. If an incompatible backend is explicitly forced (e.g. `--backend shm --assert-trace ...`), `proxyctl` rejects the execution with an actionable diagnostic message.
  - Resolved downstream envelope timestamp correlation in `coordinator.py` by extracting the authoritative `timestampNs` from staged `EnvelopeHeader` buffers, eliminating unconfirmed egress timeouts.
  - Documented in `docs/features/simulation/013-transport-backend-trace-capability-contracts.md`.

---

### 4. Studio Control Deck Chain Visualization (Resolved)
- **Problem**: In the Studio Portal landing page (`/`), selecting a chain only showed the file name, handler count, and default backend in a dropdown. The operator had no quick visual feedback on the chain's topology, channel wiring, or execution stages before clicking "Start Chain".
- **Resolution**:
  - `list_chains()` in `frontend_runner.py` now projects and exports the chain's topology (`nodes` and `edges`) in the `/api/runner/chains` response.
  - The Control Deck renders an inline staged topology flow strip grouping handlers into topological stages:
    - Splits and merges naturally render multiple handlers stacked vertically within their stage column.
    - Connectors between stages are clean directional transition arrows (`➔`) without link names, keeping the preview legible and robust across complex fan-outs and fan-ins.
  - Updates reactively when switching between chains in the dropdown.

---

### 5. Studio Control Deck Ingress PCAP Capture Visibility & Backend Dropdown Independence (Resolved)
- **Problem**:
  - In the Studio Portal Control Deck (`/`), the "Ingress PCAP Capture (Optional)" dropdown was visible across all transport backends (`file`, `socket`, `shm`, `uds`, `sim`), even though PCAP replay is strictly a capability of the simulation (`sim`) backend.
  - Furthermore, selecting a different backend in the transport dropdown inadvertently re-triggered `onChainSelected()`, which reset `selectedBackend` back to the default backend declared in the selected chain file, preventing manual backend override.
- **Resolution**:
  - Added `v-if="selectedBackend === 'sim'"` to dynamically reveal the PCAP dropdown only when running under simulation mode, hiding it for live transport backends (`socket`, `file`, `shm`, `uds`).
  - Separated the backend selection event handler to `onBackendChanged()`, allowing operators to freely override the transport backend without it resetting to the chain's default backend.

---

### 6. Channel Inspection Semantics Across Transports & Studio UI Wiretap (Resolved)
- **Problem**:
  - The inspect capabilities (`proxyctl inspect`) operated strictly in the terminal and lacked Web Studio integration. Operators observing aggregate throughput and latency on DAG edges in `/telemetry/` could not tap into an edge to inspect live payloads in transit.
  - Furthermore, transport mechanisms exhibit fundamentally different physics:
    - **`shm` (Shared Memory)**: Non-destructive mmap snooping works cleanly without advancing consumer indices or stealing messages.
    - **`file` (Filesystem)**: Naturally non-destructive by observing directory files.
    - **`socket` (UDP Datagrams)**: Direct socket re-binding with `SO_REUSEPORT` causes OS kernel packet round-robining/theft from downstream consumers.
    - **`uds` (UNIX Domain Sockets)**: Point-to-point sockets reject duplicate listeners (`EADDRINUSE`).
- **Resolution**:
  - Implemented zero-dependency wiretap engine in `tools/proxy_runner/wiretap.py`:
    - `ShmWiretap`: Maps `/tmp/proxy_shm_{channel}.dat` with `mmap.ACCESS_READ`, reading slots up to `writeIndex` without modifying or advancing `readIndex` (at offset 72). Zero contention or packet loss for downstream handlers.
    - `FileWiretap`: Watches channel directories non-destructively.
    - Network Backends (`socket` and `uds`): In zero-dependency mode, live packet snooping is intentionally omitted to protect production pipelines from message loss, returning actionable diagnostic notices to the user.
  - Exposed `/api/channels/{channel_id}/stream` (Server-Sent Events) and `/api/channels/{channel_id}/snapshot` (REST) in `tools/studio/frontend_runner.py` with rate-limited sampling (1 Hz, 5 Hz, 10 Hz) to protect the browser DOM.
  - Added clickable SVG topology edges in `/telemetry/` opening the slide-out **Channel Wiretap Drawer** with EnvelopeHeader, formatted JSON/XML, and Hexdump viewers.
  - Documented future roadmap for network backends (transport-level mirror taps and passive BPF packet capture) in `docs/features/infrastructure/015-channel-wiretap-inspection-and-zero-dependency-transports.md`.

---

### 7. Unified Configuration & Runtime Error Propagation (Double Validation)
- **Problem**:
  - **Runtime & Configuration Errors Hidden from Users**: When a handler encounters runtime or configuration errors (e.g. malformed configuration options, unknown operators/enums in rules, bind failures, or invalid messages), these errors are typically logged to stdout/stderr via `PROXY_LOG_ERROR` or handled tactically (e.g. skipping malformed route rules). There is currently no unified mechanism to surface these actionable runtime error events back to the user or operator in the Studio UI or CLI runner.
  - **Divergent Validation Logic**: Validation is often duplicated or asymmetrical across boundaries: the C++ handler parses and validates options during `onConfigure()` (e.g. via `ConfigSection` / `ConfigItem<E>`), while the UI / frontend validates user inputs against `handler.schema.json` via JSON Schema. Discrepancies between the two can allow invalid configs past the UI that fail or degrade at runtime in the C++ binary.
- **Target Architecture**:
  - **Unified Single-Source Validation Contract**: Define handler configuration parameters and validation rules in a single authoritative specification (e.g. enhanced `handler.schema.json` or exported C++ reflection metadata) so identical validation rules execute both client-side in the frontend UI forms and in-process within handler binaries.
  - **Double Validation**: Client-side validation in the Studio UI catches issues immediately before submission, and robust server-side / handler-level validation provides strict defense in depth.
  - **Live Error Event Channel / Bus**: Introduce a structured diagnostic event channel or telemetry topic where handlers publish configuration and runtime diagnostic notices (severity, rule/field context, human-readable error messages) to be streamed reactively to the Studio UI / CLI for clear operator visibility.

