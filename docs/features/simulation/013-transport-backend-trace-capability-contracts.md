# Feature Specification: Transport Backend Trace Capability Contracts & Simulation Timestamp Correlation

**Feature ID**: `013-transport-backend-trace-capability-contracts`  
**Status**: Implemented  
**Date**: November 2026  
**Related Architecture**:
- `docs/architecture/deterministic-execution-tracing.md`
- `docs/architecture/control-plane-simulation-and-telemetry.md`
- `docs/issues/RUNNING_ISSUES.md` (Issue 3)

---

## 1. Overview & Problem Statement

### 1.1 The Backend Divergence Friction
The Proxy architecture separates pipelines into distinct transport backends:
- **`sim`**: Deterministic discrete-event simulation backend executing step-by-step with coordinator hold sockets and structured `MessageResult` event streams.
- **`shm`**: High-performance shared memory IPC using lockless SPSC queues.
- **`file`**: Atomic staging and directory watcher transport.
- **`socket` / `uds`**: Kernel UDP and UNIX domain datagram transport.

Previously, running trace assertions (`--assert-trace`) or PCAP replay (`--pcap`) against chains configured with live transports (`backend = "shm"`, `backend = "socket"`) suffered from two core design issues:
1. **Implicit Tactical Hack**: `proxyctl run` silently forced `backend = "sim"` without a formal contract check or diagnostic feedback when an operator explicitly requested a live backend alongside trace assertions (Issue 3 in `RUNNING_ISSUES.md`).
2. **Nondeterministic Asynchronous Transports**: Live backends run asynchronously across kernel threads, yielding non-deterministic thread IDs, jitter, and interleaved message deliveries that diverge from deterministic reference traces.

### 1.2 Downstream Timestamp Correlation Gap
In simulation pipelines where an ingress handler (e.g. `UdpIngressHandler`) receives raw network packets, it wraps them into an `EnvelopeHeader` with the current system epoch nanosecond timestamp. When downstream handlers (e.g. `UdpEgressHandler` or `XmlVerificationHandler`) processed the message and emitted `SimBackend::onMessageResult`, the coordinator waited for events strictly matching the original PCAP packet timestamp (`expected_msg_timestamps = {packet.timestamp_ns}`). Because the envelope header timestamp was rewritten by ingress, downstream consumer events failed timestamp correlation and timed out as `unconfirmed` / `result: "Unknown"` instead of `Consumed` / `type: "egress"`. Furthermore, payload summaries in `coordinator.py` suffered from occasional 60 vs 64 character truncation mismatches against `SimBackend.cpp`.

---

## 2. Architecture & How It Works

```mermaid
flowchart TD
    CLI["proxyctl run --chain ... [--pcap / --assert-trace]"] --> CONTRACT_CHECK{"Backend Contract Check"}

    CONTRACT_CHECK -- "backend == 'sim'" --> SIM_REPLAY["InteractiveSimulationCoordinator (Deterministic Replay)"]
    CONTRACT_CHECK -- "backend in ['shm', 'socket', 'file', 'uds'] with --assert-trace" --> CONTRACT_ERR["Error: Backend declares 'live_telemetry_only'<br/>Trace assertions require '--backend sim'"]
    CONTRACT_CHECK -- "no backend override" --> DEFAULT_SIM["Default to 'sim' for PCAP / Trace Assertion"]

    subgraph Simulation Execution
        SIM_REPLAY --> INGRESS["Ingress Handler (e.g. UdpIngressHandler)"]
        INGRESS --> ENVELOPE["EnvelopeHeader with Ingress Timestamp"]
        ENVELOPE --> HOLD["Held Channel Socket (/tmp/proxy_sim_hold_*.sock)"]
        HOLD --> PARSE_TS["Extract Envelope TimestampNs from Held Buffer"]
        PARSE_TS --> WAIT["_wait_for_message_results(expected_msg_timestamps=expected_msg_ts)"]
        WAIT --> EGRESS["Egress Handler (UdpEgressHandler)"]
        EGRESS --> RESULT["Matched: Consumed / type: 'egress'"]
    end
```

### 2.1 Backend Capability Contracts (`tools/proxy_runner/contracts.py`)
Each backend transport explicitly declares its capability contract via `BackendCapabilityContract`:

| Backend | Capability | PCAP Replay | Trace Assertions | Wiretap Inspection | Description |
| :--- | :--- | :---: | :---: | :---: | :--- |
| `sim` | `DETERMINISTIC_REPLAY` | Yes | Yes | No (Interception-based) | Discrete-event stepping with hold sockets & deterministic event emission |
| `shm` | `LIVE_TELEMETRY_ONLY` | No | No | Yes (Non-destructive queue snooping) | Zero-copy shared memory lockless SPSC queues |
| `file` | `LIVE_TELEMETRY_ONLY` | No | No | Yes (Directory polling) | Filesystem atomic rename & watcher transport |
| `socket` | `LIVE_TELEMETRY_ONLY` | No | No | No (Prevents UDP theft) | UDP/IP network transport |
| `uds` | `LIVE_TELEMETRY_ONLY` | No | No | No (Prevents UDS theft) | UNIX domain datagram socket transport |

### 2.2 Envelope Timestamp Correlation in Simulation Coordinator
In `InteractiveSimulationCoordinator._advance_in_flight()`:
1. Inspects the held envelope buffer(s) staged on output channels.
2. Extracts the authoritative 8-byte big-endian or little-endian `timestampNs` from the 18-byte packed `EnvelopeHeader`.
3. Passes the extracted envelope timestamps into `_wait_for_message_results()`.
4. Fixes variable reference bug in drop handling (`dropped_trs[0]`).

---

## 3. Concrete Examples

### 3.1 Executing Trace Assertions with Auto-Sim Contract
```bash
./proxyctl run chains/example_shm_full_proxy_chain.toml \
    --pcap pcaps/sample_orders.pcap \
    --assert-trace test/traces/example_shm_full_proxy_chain.trace.json \
    --bin-dir build/gcc16-debug/bin
```
**Output**:
```text
ℹ Preparing pipeline: example_shm_full_proxy_chain.toml [backend: sim, binaryDir: ...]
ℹ Preloaded 20 packet(s) from PCAP: pcaps/sample_orders.pcap
✔ Pipeline running (3 processes).
ℹ Running simulation: processing 20 packet(s)...
✔ Simulation finished in 0.23s with 76 events.
✔ Execution trace matches reference: test/traces/example_shm_full_proxy_chain.trace.json
✔ Pipeline shutdown complete.
```

### 3.2 Explicit Incompatible Backend Validation
```bash
./proxyctl run chains/example_shm_full_proxy_chain.toml \
    --pcap pcaps/sample_orders.pcap \
    --assert-trace test/traces/example_shm_full_proxy_chain.trace.json \
    --backend shm \
    --bin-dir build/gcc16-debug/bin
```
**Output**:
```text
✖ [ERROR] Backend 'shm' declares capability 'live_telemetry_only', which does not support deterministic trace assertions or step-by-step PCAP replay.
Trace assertions require a deterministic backend contract (e.g. '--backend sim').
```

---

## 4. Verification & Tasks

- [x] Create `tools/proxy_runner/contracts.py` declaring `BackendTraceCapability`, `BackendCapabilityContract`, and `validate_trace_capability()`.
- [x] Export capability contracts in `tools/proxy_runner/__init__.py`.
- [x] Integrate capability contract validation into `tools/proxyctl/commands/run.py`.
- [x] Extract envelope timestamps in `tools/proxy_runner/coordinator.py` for exact correlation with downstream `SimBackend` events.
- [x] Fix variable lookup in `coordinator.py` drop handling (`dropped_trs`).
- [x] Add unit tests in `test/test_backend_contracts.py`.
- [x] Verify trace assertions: 76 events matching `test/traces/example_shm_full_proxy_chain.trace.json`.
- [x] Pass all 148 CTest tests and 50 Python unit tests.
