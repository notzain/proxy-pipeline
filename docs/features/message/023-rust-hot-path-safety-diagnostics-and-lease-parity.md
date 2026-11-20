# 023: Rust Hot-Path Safety, Diagnostics, DLQ, Flow Affinity, and Transport-Agnostic Lease Parity

## Overview & Problem Statement
During performance benchmarking and architectural evaluation of the Rust transition for the defense proxy middleware, a comparative analysis between the C++ engine (`core/src/handler/IHandler.cpp`, `core/src/threading/MessageDispatcher.cpp`, `core/src/threading/ThreadPoolStrategy.cpp`) and the Rust framework (`crates/proxy-core/`) revealed critical behavioral divergences on the hot path:

1. **Telemetry & Latency Accounting**: In C++, every ingress batch updates atomic counters (`messages_ingress_total`, `bytes_ingress_total`, `messages_dropped_total`) and measures end-to-end wire-to-handler latency via `nowUtc()` against the message's envelope timestamp into a fixed-bucket lock-free `latencyHistogram("message_processing_duration_us")`. Rust previously omitted this, artificially reducing syscalls and atomic memory operations.
2. **Dead-Letter Queue (DLQ) Routing**: In C++, handlers route `MessageResult::Dropped` messages to a dedicated `rejectChannel` (DLQ) when configured. Rust discarded them silently or logged with debug trace.
3. **Log-Flooding Vulnerability & Diagnostic Rate Limiting**: Under packet corruption attacks or malformed bursts, C++ applies geometric rate-limiting (`shouldLogEventCount: count <= 8 || count % 1024 == 0`). Rust logged every single malformed packet with `warn!`, introducing severe I/O blocking and thread contention under corruption.
4. **Transport-Agnostic Lease / Settlement Lifecycle**: C++ utilizes a zero-allocation `Lease` wrapping a C-ABI compatible `SettlementToken` (`Ack`, `Reject`, `Release`) enabling zero-copy shared memory and vendor SDKs to safely loan buffers to handlers without dangling pointers or buffer leaks. Rust passed borrowed slices without an agnostic ownership/settlement token.
5. **Flow Affinity Hashing**: C++ thread pool dispatch hashes stream metadata via FNV-1a to pin related packets to consistent worker threads, preserving strict per-flow FIFO order. Rust thread pool dispatch distributed tasks without flow affinity.

This feature implements complete behavioral, diagnostic, and safety parity in Rust, ensuring that Rust matches C++'s defense-grade reliability and provides fair, non-skewed benchmark comparisons.

---

## Architecture & How It Works

```mermaid
sequenceDiagram
    autonumber
    participant Input as InputChannel
    participant Strat as ExecutionStrategy / Dispatcher
    participant Telemetry as MetricsRegistry
    participant Handler as IHandler
    participant Egress as OutputChannel
    participant DLQ as RejectChannel (DLQ)

    Input->>Strat: receive_batch() -> buffers + Leases
    loop For each message in batch
        Strat->>Strat: EnvelopeView::try_from()
        alt Invalid Magic / Truncated
            Strat->>Telemetry: increment messages_dropped_total
            Strat->>Strat: should_log_event_count()? Log warning
            Strat->>Input: lease.reject()
        else Valid Envelope
            Strat->>Telemetry: record latency (now - ts) in Histogram
            Strat->>Telemetry: increment ingress counters
        end
    end
    Strat->>Handler: on_batch_received(messages, results)
    loop For each result
        alt Forwarded
            Strat->>Egress: send(frame)
            Strat->>Input: lease.ack()
        alt Consumed
            Strat->>Input: lease.ack()
        alt Dropped
            opt Reject Channel Configured
                Strat->>DLQ: send(frame)
                alt DLQ Full
                    Strat->>Telemetry: increment dlq_overflow_dropped_total
                end
            end
            Strat->>Input: lease.reject()
        end
    end
```

---

## Tasks / Checklist
- [x] Design transport-agnostic zero-allocation `SettlementToken` and `Lease` in `crates/proxy-core/src/lease.rs`.
- [x] Implement rate-limited diagnostic helper in `crates/proxy-core/src/diagnostics.rs`.
- [x] Implement lock-free `MetricsRegistry` with atomic counters and fixed-bucket `Histogram` in `crates/proxy-core/src/telemetry.rs`.
- [x] Implement flow-affinity hashing (`FNV-1a`) in `crates/proxy-core/src/threading/pool.rs`.
- [x] Update `SequentialStrategy`, `DedicatedThreadStrategy`, and `ThreadPoolStrategy` with metrics collection, DLQ routing, rate-limited logging, and lease settlement.
- [x] Update `InputChannel` with `receive_batch_with_leases`.
- [x] Implement active ring-buffer lease settlement in `crates/proxy-shm/src/ring_buffer.rs`.
- [x] Verify workspace compilation, clippy, and unit tests (`cargo test --workspace`).
