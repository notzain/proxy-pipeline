# Feature 011: Unified Developer and Operations CLI (`proxyctl`)

## 1. Overview & Problem Statement

Currently, developer and operational interactions with Proxy pipelines rely on disparate, individual scripts located in `scripts/`:
- `scripts/chain_runner.py`: Orchestrates multi-process pipelines from configuration files.
- `scripts/frontend_runner.py`: Boots the web Studio and telemetry UI.
- `scripts/send_ingress.py`: Ingress injection for testing.
- `scripts/read_telemetry.py`: Telemetry metric reader.

This disjoint toolset has several drawbacks:
1. **Inconsistent CLI Flags & Error Reporting**: Different scripts handle parameters, signal handling, and failure states differently.
2. **Missing Pre-Flight Verification**: Executing a chain with broken channel mappings, incompatible schemas, or missing handler binaries results in mid-run failures rather than clean pre-flight validation.
3. **Lack of In-Situ Diagnostics**: Developers lack an easy tool to inspect live messages on channels (hex, JSON, or packed binary envelopes) or benchmark pipelines directly from the terminal.
4. **Build Directory Confusion**: Manually passing paths to build directories across varying CMake presets (such as `debug`, `release`, `gcc16-debug`) is cumbersome and error-prone.

## 2. Architecture & How It Works

`proxyctl` introduces a unified control plane structured under `tools/proxyctl/` and accessible via `./proxyctl` at the repository root.

### Scope Boundaries: Runtime Control Plane vs. Build System
To preserve clean development hygiene and prevent over-reliance on custom wrappers:
- **Build System**: CMake presets and Conan 2 remain the exclusive source of truth for building targets (`cmake --build --preset debug`).
- **`proxyctl`**: Operates purely as an operational runtime control plane (validating topologies, supervising processes, inspecting channels, and reporting metrics).

```mermaid
flowchart TD
    User["Developer / Operator"] --> CLI["./proxyctl"]
    CLI --> Resolver["Strict Binary Resolver<br/>(--preset / --bin-dir / PROXY_PRESET)"]
    
    CLI --> Validate["validate<br/>• Topology check<br/>• Schema check<br/>• Binary presence check"]
    CLI --> Run["run<br/>• Process supervisor<br/>• Signal coordination<br/>• Colorized multiplexed logs"]
    CLI --> Inspect["inspect<br/>• Live channel sniffer<br/>• EnvelopeHeader decoder"]
    CLI --> Benchmark["benchmark<br/>• Timestamped test injection<br/>• Latency percentiles & throughput"]
    CLI --> Top["top<br/>• Live process & queue TUI"]
    CLI --> Studio["studio<br/>• Web UI launcher"]
```

### Strict Binary Directory Resolution

`proxyctl` resolves the target binary directory using an explicit resolution order without hidden guesses:
1. `--bin-dir <path>` or `-B <path>` command-line option.
2. `--preset <name>` or `-p <name>` command-line option, resolving to `build/<preset>/bin`.
3. `PROXY_BIN_DIR` environment variable.
4. `PROXY_PRESET` environment variable.
5. If none are specified, `proxyctl` terminates with an explicit, actionable error directing the user to supply `--preset` or set `PROXY_PRESET`.

## 3. Design Decisions & Rationale

- **Zero Required External Dependencies**: Implemented using pure Python 3 standard library (`argparse`, `socket`, `struct`, `subprocess`, `signal`, `json`) with graceful fallback formatting. It executes reliably across macOS, Ubuntu, and stripped OCI distroless containers without installing additional pip packages.
- **Module Reuse**: Integrates with existing validation logic in `scripts/proxy_runner/` (`schema_validator.py`, `topology.py`, `coordinator.py`, `config.py`) rather than duplicating pipeline parsing.
- **Actionable Build Guidance**: When required binaries are absent during `validate` or `run`, `proxyctl` outputs the exact `cmake --build --preset <preset> --target <handler>` command needed to build the missing binary.

## 4. Concrete Examples

### Validating a Pipeline
```bash
./proxyctl validate chains/example_socket_chain.toml -p debug
```

### Running with Synchronized Process Supervision
```bash
export PROXY_PRESET=debug
./proxyctl run chains/example_socket_chain.toml
```

### Inspecting Channel Traffic
```bash
./proxyctl inspect channel.ingress -b socket -f envelope
```

### Benchmarking Latency and Throughput
```bash
./proxyctl benchmark chains/example_socket_chain.toml -p debug --rate 10000 --duration 10
```

## 5. Tasks / Implementation Checklist

- [x] **Phase 1: Feature Scaffold & Strict Resolver**
  - [x] Create directory structure under `tools/proxyctl/`
  - [x] Implement `core/resolver.py` for strict binary directory resolution
  - [x] Implement unit tests for `resolver.py`
  - [x] Implement root `./proxyctl` entrypoint and `cli.py` dispatcher
- [x] **Phase 2: Validation Subcommand (`proxyctl validate`)**
  - [x] Implement `commands/validate.py`
  - [x] Integrate topology and channel connectivity checks
  - [x] Integrate schema validator contract checks
  - [x] Add handler binary presence check with CMake build hints
- [x] **Phase 3: Pipeline Execution Subcommand (`proxyctl run`)**
  - [x] Implement `commands/run.py`
  - [x] Implement child process supervision with synchronized SIGINT/SIGTERM
  - [x] Implement colorized output multiplexer
  - [x] Add support for `--daemon` and log level configuration
- [x] **Phase 4: Studio Launcher Subcommand (`proxyctl studio`)**
  - [x] Implement `commands/studio.py` delegating to `scripts/frontend_runner.py`
- [x] **Phase 5: Live Channel Sniffer Subcommand (`proxyctl inspect`)**
  - [x] Implement binary envelope decoder in `core/envelope.py` (V1 & V2 headers)
  - [x] Implement channel inspection for UDP socket and File backends
  - [x] Support `--format envelope|hex|json|raw`
- [x] **Phase 6: Live Monitor (`top`) and Benchmark Subcommands**
  - [x] Implement `commands/top.py` for live terminal metrics
  - [x] Implement `commands/benchmark.py` for throughput and percentile latency testing
- [x] **Phase 7: Verification & Repository Integration**
  - [x] Run full test suite for `tools/proxyctl`
  - [x] Verify execution on sample chains (`example_socket_chain.toml`, `example_file_chain.toml`)
  - [ ] Update `AGENTS.md` and `README.md`
