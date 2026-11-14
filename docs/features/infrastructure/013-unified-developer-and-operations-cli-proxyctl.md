# Feature 013: Unified Developer & Operations CLI Suite (`proxyctl`)

- **ID**: `013-unified-developer-and-operations-cli-proxyctl`
- **Subsystem**: `infrastructure`
- **Related Docs**:
  - `docs/features/infrastructure/011-unified-developer-and-operations-cli-proxyctl.md`
  - `docs/features/infrastructure/012-handler-definition-discovery-and-versioning-across-decoupled-repositories.md`
  - `docs/architecture/control-plane-simulation-and-telemetry.md`
  - `docs/issues/RUNNING_ISSUES.md`

---

## 1. Overview & Problem Statement

Prior to this work, developer and operational interactions with Proxy pipelines were fragmented across disparate, ad-hoc Python scripts in `scripts/`:
- `scripts/chain_runner.py`: Orchestrated multi-process pipelines from configuration files.
- `scripts/frontend_runner.py`: Booted the web Studio and telemetry UI.
- `scripts/send_ingress.py`: Injected test traffic into channels.
- `scripts/read_telemetry.py`: Read raw telemetry metrics.

This fragmented toolchain caused recurring developer friction:
1. **Inconsistent CLI Interfaces & Process Ergonomics**: Each script parsed arguments and signals differently, with scattered exit codes and irregular stdout multiplexing.
2. **Missing Pre-Flight Verification**: Executing a chain with broken channel mappings, missing handler binaries, or mismatched schemas caused mid-flight crashes rather than failing fast with clear diagnostic remedies.
3. **Black-Box Channel Traffic**: Operators lacked unified channel wiretapping capabilities. Inspecting live messages across transports required custom tools, and inspecting high-performance Shared Memory (`shm`) was virtually impossible without destructively consuming messages from downstream nodes.
4. **Scattered Build Directory Conventions**: Developers constantly had to remember and pass paths to build presets (e.g. `build/debug/bin`, `build/gcc16-debug/bin`, `build/release/bin`).

This feature introduces `proxyctl` as the authoritative, single-entrypoint developer and operations CLI suite for Proxy, consolidating all pipeline orchestration, validation, web studio, telemetry, and live channel inspection under a unified, modular architecture.

---

## 2. Architecture & How It Works

### CLI Suite Architecture

`proxyctl` introduces a modular command structure under `tools/proxyctl/` exposed via the `./proxyctl` executable at the repository root.

```mermaid
flowchart TD
    User["Developer / Operator"] --> CLI["./proxyctl"]
    CLI --> Resolver["Strict Binary Resolver<br/>(--preset / --bin-dir / PROXY_PRESET)"]
    
    CLI --> Validate["validate<br/>• Topology DAG validation<br/>• Dynamic schema discovery<br/>• Binary presence & build hints"]
    CLI --> Run["run<br/>• Process supervisor<br/>• Synchronized SIGINT/SIGTERM<br/>• Colorized multiplexed logs"]
    CLI --> Studio["studio<br/>• Web UI & Control Deck launcher"]
    CLI --> Inspect["inspect<br/>• Non-destructive SHM snooper<br/>• Socket, File, and UDS sniffer<br/>• EnvelopeHeader decoder<br/>• Curses interactive channel selector"]
    CLI --> Top["top<br/>• Live process & queue monitor"]
    CLI --> Benchmark["benchmark<br/>• Throughput & latency percentiles"]
```

### Module Organization & Subsystem Consolidation

The sprawling `scripts/` directory was restructured into clean, cohesive modules under `tools/`:
- `tools/proxyctl/`: The unified CLI entrypoint, command implementations (`run`, `validate`, `studio`, `inspect`, `top`, `benchmark`), binary path resolver, and binary envelope decoders.
- `tools/proxy_runner/`: Core headless pipeline orchestration engine, JSON configuration generator, schema validator, PCAP injector, and topology builder.
- `tools/studio/`: Web studio server, builder, and live telemetry frontend.
- `tools/telemetry/`: Telemetry metric collector and forwarder.

### Command Capabilities

1. **`proxyctl validate <chain>`**:
   - Performs static analysis of chain configuration files (`.toml` / `.json`).
   - Verifies channel connectivity (ensuring all inputs have matching outputs).
   - Validates handler schemas and contracts using dynamic handler discovery across in-tree and external repositories.
   - Verifies the presence of required handler binaries for the active preset and prints actionable `cmake --build` commands for missing targets.

2. **`proxyctl run <chain>`**:
   - Headless multi-process supervisor executing the handler graph.
   - Synchronizes process group shutdown on `SIGINT` / `SIGTERM`.
   - Formats and colorizes stdout/stderr streams per handler.
   - Preserves telemetry namespace prefixes (e.g. `chain_name.handler_name.*`) so metrics seamlessly flow into Studio and external StatsD collectors.

3. **`proxyctl studio`**:
   - Launches the Web Studio portal, chain visualizer, and telemetry dashboard at `http://127.0.0.1:8080`.

4. **`proxyctl inspect [channel]`**:
   - Live packet inspector supporting multiple backend transports (`shm`, `file`, `socket`, `uds`).
   - Decodes Proxy binary envelope headers (V1/V2 timestamps, trace IDs, payloads) as well as raw JSON and hex.
   - **Non-Destructive Shared Memory Snooping**: Maps `/tmp/proxy_shm_*.dat` ring buffers with `mmap.ACCESS_READ`. Snoops slots based on `writeIndex` without modifying `readIndex`, allowing operators to inspect live traffic without stealing packets from production handlers.
   - **Active Chain Auto-Detection & Interactive Selector**: Automatically detects running chains from the Studio status API, resolves logical channel names to physical endpoints, and presents a curses-based interactive menu to pick channels with `↑`/`↓` and `Enter`.

5. **`proxyctl top` & `proxyctl benchmark`**:
   - Terminal-based process and queue inspector and end-to-end benchmark injector with percentile latency calculations.

---

## 3. Non-Destructive Shared Memory Snooping Deep-Dive

Because standard tools cannot inspect lock-free shared memory without kernel modules, `proxyctl inspect` embeds a non-destructive reader directly:

```mermaid
sequenceDiagram
    autonumber
    participant Producer as Native Producer (e.g. dummy_send)
    participant SHM as Memory-Mapped Ring Buffer (/tmp/proxy_shm_*.dat)
    participant Consumer as Native Consumer (e.g. print_handler)
    participant Snooper as proxyctl inspect (Python mmap ACCESS_READ)

    Producer->>SHM: push() commits slot and increments writeIndex
    Consumer->>SHM: popInto() reads slot and increments readIndex
    Note over Snooper: Snooper opens mmap with ACCESS_READ<br/>Reads writeIndex at offset 64
    Snooper->>SHM: Reads slot at (local_pos and mask) without touching readIndex
    Snooper->>Snooper: Unpacks EnvelopeHeader (magic, len, payload)
    Snooper-->>User: Prints formatted envelope / JSON / hex dump
    Note over Consumer: Consumer processes slot undisturbed (zero messages dropped)
```

---

## 4. Concrete Examples & Usage Workflows

### Validating a Pipeline Topology
```bash
./proxyctl validate chains/example_shm_chain.toml -p debug
```

```text
✔ Chain topology valid: 3 handlers, 2 channels
✔ Handler schemas and contracts verified
✔ All required handler binaries exist in build/debug/bin
```

### Running with Headless Supervision
```bash
export PROXY_PRESET=debug
./proxyctl run chains/example_shm_chain.toml
```

### Live Interactive Channel Inspection
Running `proxyctl inspect` without arguments while a chain is running automatically launches the interactive picker:
```bash
./proxyctl inspect
```

```text
=== Proxy Channel Inspector - example_shm_chain.toml ===
Select a channel to snoop (UP/DOWN or j/k to navigate, ENTER to select, q to exit):

> [shm   ] orders_raw           -> /tmp/proxy_shm_orders_raw.dat    (dummy_send -> xml_verification_handler)
  [shm   ] orders_verified      -> /tmp/proxy_shm_orders_verified.dat (xml_verification_handler -> print_handler)
```

Hitting **Enter** immediately begins live envelope streaming:
```text
ℹ Snooping shared memory ring buffer at /tmp/proxy_shm_orders_verified.dat [capacity: 1024, writeIndex: 42]... (Ctrl+C to stop)
--- [Message #1 (101 bytes)] ---
  Magic:       0x5058 (OK)
  Version:     1
  Protocol:    0
  Timestamp:   1794619230037257000 ns (2026-11-14T01:20:30.037257+00:00)
  Metadata:    0 bytes
  Payload:     83 bytes
  Payload content:
  <order id="1001"><symbol>AAPL</symbol><qty>50</qty><price>180.25</price></order>
```

### Inspecting Logical Channels Directly
```bash
./proxyctl inspect orders_raw -n 5
```

---

## 5. Tasks / Implementation Checklist

- [x] **Phase 1: Toolchain Consolidation & Restructuring**
  - [x] Move disparate `scripts/` into structured modules under `tools/` (`proxy_runner`, `studio`, `telemetry`)
  - [x] Create root `./proxyctl` executable and `tools/proxyctl/` package
  - [x] Implement strict build directory resolver (`core/resolver.py`) with environment variable and preset fallback
  - [x] Implement unit tests for binary resolution and envelope parsing

- [x] **Phase 2: Core Subcommands (`validate`, `run`, `studio`)**
  - [x] Implement `proxyctl validate` with topology checks, schema verification, and missing binary detection
  - [x] Implement `proxyctl run` with process group supervision and colorized log multiplexing
  - [x] Preserve telemetry namespace prefixes in runner and C++ HandlerRunner
  - [x] Implement `proxyctl studio` wrapping frontend runner with context synchronization

- [x] **Phase 3: Live Diagnostics & Channel Snooping (`inspect`, `top`, `benchmark`)**
  - [x] Implement binary EnvelopeHeader decoder (`core/envelope.py`)
  - [x] Implement channel inspect for socket, file, and UDS transports
  - [x] Implement non-destructive `shm` snooping with read-only `mmap`
  - [x] Implement active chain auto-detection via Studio runner API
  - [x] Implement curses-based interactive channel selector
  - [x] Support logical channel name resolution directly from CLI arguments
  - [x] Implement `proxyctl top` live monitor and `proxyctl benchmark` load injector

- [x] **Phase 4: Documentation & System Specifications**
  - [x] Update living system architecture specification (`docs/architecture/control-plane-simulation-and-telemetry.md`)
  - [x] Document dynamic schema discovery across external repositories (`docs/features/infrastructure/012-...`)
  - [x] Document unified `proxyctl` suite and live inspection in chronological feature doc `013`
  - [x] Update running issues register with channel inspection semantics and UI considerations (`docs/issues/RUNNING_ISSUES.md`)
