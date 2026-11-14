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

### 3. Trace Assertions Backend Requirement
- **Problem**: When running trace assertions (`--assert-trace`), chains originally configured with `backend = "shm"` or `backend = "socket"` failed trace diffs because live transports produce different timing, thread IDs, and memory addresses compared to the deterministic simulator.
- **Current Tactical Workaround**:
  - `proxyctl run` automatically forces the backend override to `"sim"` when `--pcap`, `--assert-trace`, or `--export-trace` flags are present (unless explicitly overridden).
- **Long-Term Target Architecture**:
  - Formalize trace capability contracts per backend: declare whether a backend supports deterministic replay vs. live telemetry-only capture.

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

### 6. Channel Inspection Semantics Across Transports & Studio UI Wiretap
- **Problem**:
  - The inspect capabilities (`proxyctl inspect`) currently operate in the terminal, but the transport mechanisms have fundamentally different physics:
    - **`shm` (Shared Memory)**: Non-destructive mmap snooping works cleanly without advancing consumer indices or stealing messages.
    - **`file` (Filesystem)**: Naturally non-destructive by observing directory files.
    - **`socket` (UDP Datagrams)**: Binding an external socket listener on the same UDP port risks packet theft/round-robining by the OS kernel unless multicast or socket mirroring is used.
    - **`uds` (UNIX Domain Sockets)**: Point-to-point sockets reject duplicate listeners; external snooping cannot attach without disconnecting the consumer.
    - **`sim` (Simulation)**: Fully observable via deterministic trace memory, but currently requires coordinator introspection.
  - Additionally, operators in the Web Studio (`/telemetry/` or `/dashboard/`) can observe aggregate throughput and latency on DAG edges, but cannot tap into an edge to inspect live payloads (e.g. XML orders, JSON events, Envelope headers, or hex dumps) in transit.
- **Architectural Constraints & Design Agreements**:
  - **No Unthrottled Browser Streaming**: High-throughput backends (`shm` at millions of msgs/sec) must never stream a firehose to a browser DOM. Any UI snooper must enforce **rate-limited sampling** (e.g. at most 5 samples/sec or fixed count *N*).
  - **Transport-Safe Tapping**:
    - For `shm` and `file`: Direct read-only snooping via background thread.
    - For `socket` and `uds`: Live snooping requires either a transparent in-memory mirror tap (`SplitHandler` / `FanOutHandler`) or loopback PCAP capture rather than raw socket re-binding.
  - **Security & Data Redaction**: Payload snooping exposes sensitive message data (PII, order values). Provide configuration to disable payload snooping in production environments or mask sensitive fields.
- **Desired Feature / Enhancement**:
  - **Clickable Topology Edges in Web Studio**: Allow operators to click on any channel connection / edge in the Live Chain Overview DAG (`/telemetry/` or `/dashboard/`).
  - **Live Snooper Side Panel / Modal**: Surface a live packet snoop stream in the UI powered by an SSE or WebSocket endpoint (`/api/channels/{channel_id}/stream`) with sampled packet delivery.
  - **Payload Views**: Support toggling between Envelope Header metadata, formatted JSON/XML payloads, and Wireshark-style hexdump streams in real time.
  - **Post-Mortem / Offline Ring Buffer Inspection**: Allow inspecting stopped `shm` files and `file` backend directories directly from the UI or CLI to diagnose crashes after a pipeline halts.

