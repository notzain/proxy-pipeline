# Control Plane, Interactive Simulation & Telemetry

## 1. Overview & Problem Statement
Distributed, multi-process message pipelines are notoriously difficult to observe, test, and debug:
- **Observability Gap**: When processing hundreds of thousands of messages per second across independent processes, understanding channel backlog depths, packet drop rates, and p99 latencies requires a lightweight telemetry aggregation mechanism that does not degrade pipeline throughput.
- **The "Black Box" Debugging Problem**: When an order is dropped or misrouted four hops into an IPC pipeline, attaching debuggers (`gdb`/`lldb`) across five active processes simultaneously is virtually impossible and destroys timing relationships.
- **Deterministic Replay**: Verifying that a new routing rule or validator behaves identically across edge-case packets requires reproducible execution traces.

The Proxy system provides a **Python and Web-based Control Plane**:
1. **Unified Developer & Operations CLI (`proxyctl`)**: Authoritative command-line interface providing `run`, `validate`, `inspect`, `studio`, `top`, `benchmark`, and `docker` subcommands.
2. **Unified Web Studio & Control Plane Runner (`tools/studio/frontend_runner.py`)**: Authoritative landing portal (`http://localhost:8080/`), persistent background service, DAG visual builder (`/builder/`), simulation visualizer (`/dashboard/`), and real-time telemetry dashboard (`/telemetry/`). Features a responsive Control Deck with staged pipeline topology preview, decoupled backend transport overrides, and dedicated `pcaps/` capture integration.
3. **Interactive Step-Wise Simulation Coordinator (`tools/proxy_runner/coordinator.py`)**: Multi-process socket hold interception, multi-trace fan-out aggregation, and dynamic payload generator injection.
4. **Real-Time StatsD Ingestion & Telemetry Aggregator (`tools/telemetry/collector.py` & embedded collector)**: Collects metrics over UDP port 8125 with lock-free hot path recording, namespace filtering, and dynamic SVG DAG projection.
5. **Headless Multi-Process Pipeline Supervisor (`proxyctl run` & `tools/proxy_runner/server.py`)**: Focused exclusively on process spawning, isolated handler JSON generation, process-group signal routing, and CI trace assertions.
6. **Live & Offline Channel Inspector (`proxyctl inspect`)**: Non-destructive packet snooper supporting `shm` (memory-mapped ring buffers), `file`, `socket`, and `uds` with envelope, JSON, and hex decoders, featuring automatic chain discovery and curses menu navigation.

---

## 2. Interactive Step-Wise Simulation (`proxy_runner`)

The simulation architecture allows developers to step real compiled C++ binaries packet-by-packet in a browser GUI.

```mermaid
sequenceDiagram
    autonumber
    actor Dev as Developer (Browser Web UI)
    participant Server as proxy_runner.server (HTTP/REST)
    participant Coord as InteractiveSimulationCoordinator
    participant SimIn as /tmp/proxy_sim_<channel>.sock
    participant CppHandler as Native C++ Handler (backend-sim)
    participant HoldSock as /tmp/proxy_sim_hold_<channel>.sock
    participant EventSock as /tmp/proxy_sim_events.sock

    alt Dynamic Generator Trigger
        Dev->>Server: POST /api/simulation/trigger { node, payload? }
        Server->>Coord: trigger_generator(node, custom_payload)
        Coord->>Coord: Frame MessageView (0x5058, len, payload) & place into hold storage
        Coord-->>Server: Synthetic packet created & staged at hold socket
    else Step Forward (PCAP Ingress or Downstream Forward)
        Dev->>Server: Click "Step Forward" (or press Space)
        Server->>Coord: step()
        Coord->>SimIn: Transmits current staged/held envelope to consumer socket
        SimIn->>CppHandler: SimInputChannel receives packet
        Note over CppHandler: Executes actual C++ logic<br/>(e.g. OrderValidationHandler)
        CppHandler->>EventSock: Emits MessageResult (Forwarded, Consumed, or Dropped)
        CppHandler->>HoldSock: SimOutputChannel writes forwarded packet to hold socket
        EventSock-->>Coord: MessageResult event (outcome, latency, reasons)
        HoldSock-->>Coord: Intercepts held packet bytes
        Coord-->>Server: Broadcasts state update & packet diff
        Server-->>Dev: UI updates node animations, fields & branch highlighting
    end
```

### How It Works:
1. **The `sim` Backend (`backend-sim`)**:
   - Native C++ handlers are compiled with the `sim` backend (`<handler>_sim`).
   - Instead of writing directly to downstream channels, `SimOutputChannel` redirects outgoing messages into a UNIX hold socket (`/tmp/proxy_sim_hold_<channel>.sock`).
   - Handlers emit their exact internal `MessageResult` (e.g. `Forwarded`, `Consumed`, `Dropped` with error codes) to `/tmp/proxy_sim_events.sock`.
2. **The Coordinator (`InteractiveSimulationCoordinator`)**:
   - Manages packet queues loaded from `.pcap` files or synthetic generators.
   - Holds in-flight messages between pipeline stages. When the user clicks "Step Forward" (or triggers an automated test step), the coordinator releases the held message into the next handler's input channel.
   - **Autonomous Generator Control & Timer Freezing**: When running chains in simulation mode, autonomous generator nodes (like `dummy_send`) have their periodic timers paused (`dummy.delay_ms=999999999`) to prevent uncontrolled emissions.
   - **Synthetic Generation & Hold Storage**: When the user triggers a generator emit event (e.g. via the UI or `POST /api/simulation/trigger`), the coordinator frames the message payload using standard `MessageView` binary wire framing (`0x5058` magic) directly into hold storage (`active_in_flight["held_data"]`). It supports both default statically configured payloads (`dummy.message`) and dynamic custom payloads (XML, JSON, raw text). Subsequent "Step" operations deliver the held envelope directly into the downstream handler's socket (`/tmp/proxy_sim_<channel>.sock`), requiring zero modification to `backend/sim` or the C++ generator handlers.
3. **The Web Dashboard**:
   - Renders a live SVG DAG of the active pipeline topology.
   - Highlights packet movements, visualizes field-level payload diffs, and displays dropped packet diagnostics.
   - Provides split-button controls on generator nodes (`⚡ Trigger Emit` for immediate default emission, and `✏️` for opening the dynamic custom payload modal).

---

## 3. Real-Time Telemetry & Metrics Architecture

```mermaid
flowchart LR
    subgraph Handlers ["C++ Handler Processes"]
        H1["Handler 1 (MetricsRegistry)"]
        H2["Handler 2 (MetricsRegistry)"]
        HN["Handler N (MetricsRegistry)"]
    end

    subgraph StatsD ["Non-Blocking UDP Export"]
        EXP1["StatsDExporter (UDP 8125)"]
        EXP2["StatsDExporter (UDP 8125)"]
        EXPN["StatsDExporter (UDP 8125)"]
    end

    subgraph Collector ["Telemetry Server (tools/telemetry/collector.py)"]
        UDP_SRV["UDP StatsD Receiver Thread (Port 8125)"]
        AGG["In-Memory Aggregator (Percentiles, Rates, Gauges)"]
        HTTP_SRV["HTTP Server (Unified Port 8080) /api/metrics & /api/topology"]
    end

    subgraph Dashboard ["Live Web Dashboard (tools/studio/telemetry_dashboard.html)"]
        BROWSER["Browser UI (Polled every 1000ms via fetch)"]
    end

    H1 --> EXP1
    H2 --> EXP2
    HN --> EXPN

    EXP1 -->|UDP Datagrams| UDP_SRV
    EXP2 -->|UDP Datagrams| UDP_SRV
    EXPN -->|UDP Datagrams| UDP_SRV

    UDP_SRV --> AGG
    AGG --> HTTP_SRV
    HTTP_SRV -->|JSON REST Responses| BROWSER
```

### Metrics Pipeline Highlights:
- **Zero-Lock, Zero-Alloc Hot Path**: Core pipeline metrics (`messages_ingress_total`, `bytes_ingress_total`, `messages_dropped_total`, `dlq_overflow_dropped_total`, backpressure counters, and `message_processing_duration_us`) live as direct stable members on `MetricsRegistry` with `noexcept` fast-path accessors—avoiding global mutex locks, heap `std::string` allocations, and map lookups on every batch. `Histogram::observe()` performs a single O(log N) `std::lower_bound` + 1 atomic bucket increment (computing cumulative counts on `snapshot()`), and `observeMessageLatencies()` skips `nowUtc()` reads when timestamps are absent.
- **Decoupled Exporter Thread**: A background thread flushes batched StatsD UDP datagrams (`statsd.host:statsd.port`), having zero impact on packet processing latency.
- **Embedded Web Dashboard**: `read_telemetry.py` serves the static HTML/CSS dashboard and exposes lightweight `/api/metrics` JSON endpoints, polled every second by `telemetry_dashboard.html`.

---

## 4. Multi-Process Pipeline Orchestration (`proxyctl run`)

- **Dedicated Headless Supervisor**: Refocused strictly on process lifecycle management, environment resolution, and process-group signal delivery (`os.killpg(pid, SIGINT)`). Stripped of web server hosting to prevent connection drops on chain restarts.
- **Topology Resolution**: Automatically resolves handler binary targets across backends (`file`, `socket`, `uds`, `shm`, `sim`, `vendor`) and generates isolated temporary configuration files.
- **Trace Assertion & CI Verification**: Captures normalized execution traces (`--trace`) and asserts identity against golden baselines (`--assert-trace`), failing with exact line and column locations if divergence occurs.
- **Decoupled Web Studio Integration**: Managed in the background by `tools/studio/frontend_runner.py` via REST endpoints (`/api/runner/start`, `/api/runner/stop`, `/api/runner/status`, `/api/runner/chains`, `/api/runner/pcaps`).
  - **Topology Projection**: `/api/runner/chains` exposes resolved topology nodes and edges for every chain in `chains/`.
  - **Staged Pipeline Preview**: Control Deck renders an inline topology preview grouping handlers into topological stages with clean flow connectors, supporting splits and merges without visual distortion.
  - **Decoupled Backend Overrides**: Operators can freely override the transport backend without the selection snapping back to the chain's default.
  - **Dedicated PCAP Directory (`pcaps/`)**: The Control Deck scans `pcaps/` for packet capture fixtures, showing the PCAP selector only when the `sim` backend is active and hiding it without layout jitter.
- **Telemetry Auto-Injection**: Injects `PROXY_TELEMETRY_HOST` / `PROXY_TELEMETRY_PORT` and explicit `telemetry.prefix` blocks into generated handler configs so every spawned process streams metrics directly to the local StatsD collector.

---

## 5. Channel Traffic Inspection & Studio UI Wiretap (`proxyctl inspect` & SSE Streaming)

The Proxy architecture provides non-destructive snooping of message traffic both via CLI and interactive Web UI:

- **Non-Destructive Shared Memory Snooping (`-b shm`)**: Memory-maps ring buffer files in read-only mode (`mmap.ACCESS_READ`), tails committed slot payloads up to `writeIndex` without modifying `readIndex` (at offset 72), and decodes Proxy `EnvelopeHeader` frames without contention or message stealing.
- **Auto-Discovery & Context Awareness**: Automatically queries the running Studio runner or parses offline chain files (`.toml`) to detect transport backends and channel paths.
- **Interactive Terminal UI**: Provides a curses-based menu to navigate channels, display producer/consumer roles, and view decoded packet streams, raw bytes, JSON trees, or hexdumps.
- **Zero-Dependency Transport Policy & Network Safety**:
  - Live wiretap is supported for `shm`, `file`, and `sim` using Python standard library primitives.
  - Direct socket re-binding on UDP (`socket`) with `SO_REUSEPORT` causes OS kernel packet round-robining / theft from downstream handlers, and `uds` rejects duplicate bindings. In zero-dependency mode, live packet snooping is intentionally omitted for `socket` and `uds` with clear diagnostic feedback, preventing pipeline corruption.
- **Studio Wiretap & Server-Sent Events (SSE)**:
  - In the Live Telemetry Dashboard (`/telemetry/`), operators can click any channel edge in the SVG DAG to open the **Channel Wiretap Drawer**.
  - Powered by `/api/channels/{channel_id}/stream` (SSE) and `/api/channels/{channel_id}/snapshot` (JSON).
  - Enforces rate-limited sampling (1 Hz, 5 Hz, 10 Hz) to prevent browser DOM freezing on high-throughput pipelines.
  - Supports EnvelopeHeader, pretty-printed JSON/XML, and 16-byte offset hexdump viewing.


