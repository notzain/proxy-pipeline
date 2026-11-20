# Technical Architecture & Engineering Improvements (`IMPROVEMENTS.md`)

This document details the concrete technical designs, proposed code changes, data structures, and pseudocode necessary to elevate the Proxy project from an alpha/early-beta state to a hardened, enterprise-ready messaging framework.

---

## 1. Observability, Tracing & Resilience

### 1.1 Distributed Tracing & W3C Trace Context Propagation

#### What Should Change
1. **Envelope Header Expansion (`Backend::EnvelopeHeader`)**:
   Add a 16-byte `traceId` (UUID/128-bit) and an 8-byte `spanId` (64-bit) alongside 1-byte trace flags (W3C Trace Context standard).
2. **Context Propagation in `IHandler`**:
   Propagate span context through message views and auto-create parent/child spans across input and output channel boundaries.
3. **OpenTelemetry Trace Exporter**:
   Introduce a zero-dependency OTLP/HTTP or OTLP/gRPC exporter sink in `core` that dispatches batches of completed span records.

#### Technical Details & Data Structures
Update the packed wire protocol layout in `backend/interface/include/backend/message/EnvelopeHeader.hpp`:

```cpp
namespace Backend {
namespace V2 {
    inline constexpr std::uint8_t Version = 2;

#pragma pack(push, 1)
    struct EnvelopeHeader {
        std::uint16_t magic { EnvelopeMagic };        // 0x5058 ('PX')
        std::uint8_t  version { Version };             // 2
        ProtocolId    protocol { RawProtocol };        // Protocol identifier
        std::uint16_t metadataLength { 0 };
        std::uint32_t payloadLength { 0 };
        std::uint64_t timestampNs { 0 };

        // Distributed Tracing Context (W3C standard: 25 bytes)
        std::uint8_t  traceId[16] { 0 };               // 128-bit Trace ID
        std::uint8_t  spanId[8] { 0 };                 // 64-bit Current Span ID
        std::uint8_t  traceFlags { 1 };                // Bit 0 = sampled
    };
#pragma pack(pop)

    static_assert(sizeof(EnvelopeHeader) == 43, "EnvelopeHeader V2 must be exactly 43 bytes packed");
}
}
```

#### Pseudocode Implementation

```cpp
// core/src/handler/TracingHandlerRunner.cpp
void processMessageWithTrace(IHandler& handler, const Backend::MessageView& msg) {
    // 1. Extract W3C Trace Context from envelope
    auto parentContext = TraceContext::fromEnvelope(msg.header());
    
    // 2. Start active processing span
    Span currentSpan = Tracer::get().startSpan(handler.name() + ".process", parentContext);
    currentSpan.setAttribute("handler.type", handler.typeName());
    currentSpan.setAttribute("message.bytes", msg.payloadLength());

    try {
        // 3. Delegate to handler step
        handler.onMessageReceived(msg);
        currentSpan.setStatus(SpanStatus::Ok);
    } catch (const std::exception& ex) {
        currentSpan.setStatus(SpanStatus::Error, ex.what());
        currentSpan.recordException(ex);
        throw;
    } finally {
        currentSpan.end(); // Calculates duration using steady_clock
    }
}
```

- **Why It Should Change**: Single-node logging and StatsD counters cannot measure inter-process network latencies, hop queues, or causality across multi-handler pipelines.
- **Benefit**: Native flame graphs in Jaeger/Datadog, immediate visualization of latency outliers, and deterministic transaction correlation.

---

### 1.2 Backpressure Signaling & Flow Control

#### What Should Change
1. Introduce feedback signaling on `IOutputChannel` (`send()` returning `ChannelStatus::{Ok, Full, Throttled}`).
2. Implement queue watermark thresholds in `Core::Threading` and lockless queues (`SpscQueue`).
3. Add upstream pause/resume coordination in `IInputChannel`.

#### Pseudocode Implementation

```cpp
enum class ChannelStatus {
    Accepted,
    HighWatermarkReached, // Downstream queue > 80% capacity
    QueueFull             // Downstream buffer full, drop or block required
};

class BackpressureController {
public:
    explicit BackpressureController(std::size_t highWatermark, std::size_t lowWatermark)
        : m_highWatermark(highWatermark)
        , m_lowWatermark(lowWatermark) {}

    ChannelStatus evaluate(std::size_t currentQueueDepth) {
        if (currentQueueDepth >= m_highWatermark) {
            m_throttling.store(true, std::memory_order_relaxed);
            return ChannelStatus::HighWatermarkReached;
        }
        if (m_throttling.load(std::memory_order_relaxed) && currentQueueDepth <= m_lowWatermark) {
            m_throttling.store(false, std::memory_order_relaxed);
        }
        return ChannelStatus::Accepted;
    }

private:
    std::size_t m_highWatermark;
    std::size_t m_lowWatermark;
    std::atomic<bool> m_throttling{false};
};

// In Pipeline Step:
if (outputChannel->send(frame) == ChannelStatus::HighWatermarkReached) {
    // Dynamically pause reading from socket/file to prevent memory blow-up
    inputChannel->pauseIngress();
}
```

- **Why It Should Change**: Fast producers overwhelm slow downstream consumers (e.g., XML validators or file writers), causing unconstrained memory consumption or uncoordinated message drops.
- **Benefit**: Bounded memory footprint, eliminated OOM crashes during traffic bursts, and predictable end-to-end throughput regulation.

---

### 1.3 Standardized Dead Letter Queue (DLQ) & Poison Pill Routing

#### What Should Change
1. Implement a universal `DeadLetterEnvelope` containing error codes, handler stack identifiers, rejection reasons, and raw unparsed payloads.
2. Provide a default fallback output channel (`"dlq"`) configured per pipeline in `chain_runner` / `HandlerRunner`.

#### Pseudocode Implementation

```cpp
struct DeadLetterHeader {
    std::uint32_t errorCode;
    std::uint64_t failureTimestampNs;
    char failedHandler[32];
    char reason[128];
};

void XmlVerificationHandler::onMessageReceived(const Backend::MessageView& msg) {
    auto xmlResult = parseXml(msg.payload());
    if (!xmlResult.isValid()) {
        // Build DLQ packet with diagnostic header + offending bytes
        auto dlqPayload = buildDlqEnvelope(
            ErrorCode::SchemaValidationFailed,
            name(),
            xmlResult.errorMessage(),
            msg.payload()
        );
        
        m_dlqChannel->send(dlqPayload);
        Proxy::Log::warn("Message rejected by {}: routing to DLQ. Reason: {}", name(), xmlResult.errorMessage());
        return;
    }
    
    // Forward valid message downstream
    m_outputChannel->send(msg.payload());
}
```

- **Why It Should Change**: Corrupted or schema-violating messages are currently discarded silently or merely logged to stderr, leaving zero forensic trace of payload bytes.
- **Benefit**: Guarantees zero data loss, preserves bad payloads for offline analysis, and enables automated payload replay once downstream parsers are patched.

---

## 2. Transports & Protocols

### 2.1 Reliable Stream Transport (TCP with Framing & TLS 1.3)

#### What Should Change
- Add `backend/tcp` implementing `IBackend`.
- Support wire framing via a state machine that handles segmented stream frames:
  - **Length-Delimited Framing**: Big-endian 4-byte prefix.
  - **Delimited Framing**: Configurable delimiter (e.g. `\r\n`).
- Optional TLS session encryption wrapping POSIX sockets via OpenSSL `SSL_read`/`SSL_write`.

#### Pseudocode Implementation

```cpp
class TcpFramingParser {
public:
    enum class State { AwaitingLength, AwaitingPayload };

    std::optional<std::vector<std::byte>> parseChunk(Common::Compat::span<const std::byte> chunk) {
        m_buffer.insert(m_buffer.end(), chunk.begin(), chunk.end());

        if (m_state == State::AwaitingLength) {
            if (m_buffer.size() < sizeof(std::uint32_t)) {
                return std::nullopt; // Incomplete length header
            }
            m_expectedPayloadSize = readBigEndian32(m_buffer.data());
            m_state = State::AwaitingPayload;
        }

        if (m_state == State::AwaitingPayload) {
            std::size_t totalFrameSize = sizeof(std::uint32_t) + m_expectedPayloadSize;
            if (m_buffer.size() < totalFrameSize) {
                return std::nullopt; // Incomplete body
            }

            // Extract extracted payload
            std::vector<std::byte> message(
                m_buffer.begin() + sizeof(std::uint32_t),
                m_buffer.begin() + totalFrameSize
            );
            m_buffer.erase(m_buffer.begin(), m_buffer.begin() + totalFrameSize);
            m_state = State::AwaitingLength;
            return message;
        }
        return std::nullopt;
    }

private:
    State m_state { State::AwaitingLength };
    std::size_t m_expectedPayloadSize { 0 };
    std::vector<std::byte> m_buffer;
};
```

- **Why It Should Change**: UDP datagrams (`backend/socket`) are lossy and non-routable over untrusted or strictly firewalled corporate networks requiring stream-level TLS.
- **Benefit**: Enterprise network compatibility, guaranteed delivery ordering, and cryptographically secure transports.

---

### 2.2 Kernel-Bypass Ingress (AF_XDP / Linux io_uring)

#### What Should Change
- Create `backend/af_xdp` using Linux XDP sockets (`libbpf` / UMEM ring buffers).
- Direct ingress frames straight from network card RX descriptors into `Common::Memory::BufferPool` chunks without traversing the kernel network stack.

#### Architecture & Flow

```
[ NIC RX Queue ] 
       │ (DMA)
       ▼
 [ UMEM Frame ]  <── Zero-Copy ring shared between NIC driver & user-space
       │
       ▼
 [ AF_XDP Socket (XSK) ]
       │ xsk_ring_cons__peek()
       ▼
 [ Proxy Ingress Channel ] ──> [ Common::Memory::BufferSlice ] ──> [ Handler Pipeline ]
```

- **Why It Should Change**: Standard kernel socket APIs (`recvfrom`) incur syscall traps, sk_buff allocations, and data copies that cap ingress performance under heavy packet rates.
- **Benefit**: Sub-microsecond latency and 10x packet processing rates (5M+ pkts/sec per core).

---

### 2.3 Zero-Copy Binary Serialization (FlatBuffers / Cap'n Proto)

#### What Should Change
- Integrate flat binary table layouts into `Core::Serialization`.
- Provide schema-driven serializers that read and write directly to contiguous byte buffers without intermediate conversion to DOM trees (`Ir::Value`).

#### Pseudocode Implementation

```cpp
// Schema: MarketOrder.fbs
// struct Order { id: uint64, symbol: string, price: double, volume: uint32 }

class OrderMessageAccessor {
public:
    explicit OrderMessageAccessor(Common::Compat::span<const std::byte> memory)
        : m_root(GetOrderRoot(memory.data())) {}

    [[nodiscard]] std::uint64_t orderId() const noexcept { return m_root->id(); }
    [[nodiscard]] std::string_view symbol() const noexcept { return m_root->symbol()->string_view(); }
    [[nodiscard]] double price() const noexcept { return m_root->price(); }
    [[nodiscard]] std::uint32_t volume() const noexcept { return m_root->volume(); }

private:
    const Generated::Order* m_root;
};

// Handler execution with ZERO allocations:
void TradingHandler::onMessageReceived(const Backend::MessageView& view) {
    OrderMessageAccessor order(view.payload());
    if (order.price() > 100.0) {
        executeTrade(order.symbol(), order.volume());
    }
}
```

- **Why It Should Change**: Parsing XML/JSON creates dynamic allocations and intermediate tree nodes (`std::string`, `Ir::Value`), causing CPU cache thrashing.
- **Benefit**: Zero memory allocations during payload traversal, optimized cache locality, and maximum throughput.

---

## 3. Developer Tooling & Operational Control Plane

### 3.1 Unified Developer & Operations CLI (`proxyctl`)

#### What Should Change
- Replace disjoint scripts (`chain_runner.py`, `build-oci.sh`, `run_sim.py`) with a cohesive Python or C++ CLI tool `proxyctl`.

#### Command Structure
```
proxyctl
├── build       [--backend=<backend>] [--preset=<preset>]
├── validate    <chain.toml>            (validates channel bindings & schemas)
├── run         <chain.toml> [--daemon] (launches pipeline process group)
├── inspect     <channel-name>          (attaches live sniffer to inspect traffic)
├── benchmark   <chain.toml>            (runs automated latency/throughput tests)
└── top         [--pid=<pid>]           (live terminal dashboard of queue depth and drop rate)
```

#### Pseudocode Implementation (`tools/proxyctl`)
```python
# tools/proxyctl/cli.py
import click

@click.group()
def cli():
    """Proxy Unified Management Interface."""
    pass

@cli.command()
@click.argument('chain_file', type=click.Path(exists=True))
def validate(chain_file):
    """Validate handler chain graph connectivity and schema compatibility."""
    config = load_chain(chain_file)
    graph = build_handler_graph(config)
    dangling_channels = graph.find_unconnected_channels()
    if dangling_channels:
        click.secho(f"Configuration error: Dangling channels {dangling_channels}", fg="red")
        sys.exit(1)
    click.secho("Chain configuration valid.", fg="green")

@cli.command()
@click.argument('chain_file', type=click.Path(exists=True))
@click.option('--bin-dir', default="./build/bin")
def run(chain_file, bin_dir):
    """Run pipeline orchestration."""
    orchestrator = ProcessChainOrchestrator(chain_file, bin_dir)
    orchestrator.start()
```

- **Why It Should Change**: Developers and DevOps engineers currently execute multiple disparate scripts with distinct flags and argument conventions.
- **Benefit**: Consistent UX, self-documenting CLI, consolidated error messaging, and automated configuration verification before process launch.

---

### 3.2 Dynamic Configuration Hot-Reloading

#### What Should Change
- Implement a dedicated background control thread inside `HandlerRunner` listening on `SIGHUP` or a private local Unix Domain Socket (`control.sock`).
- Allow hot updates to logging levels, filter rules, metrics flush rates, and route mappings without restarting the application.

#### Pseudocode Implementation

```cpp
void HandlerRunner::listenForControlCommands(Common::Compat::stop_token stopToken) {
    LocalUdsServer controlServer("/tmp/proxy_" + std::to_string(getpid()) + ".sock");
    
    while (!stopToken.stop_requested()) {
        auto command = controlServer.acceptCommand(100ms);
        if (!command) continue;

        if (command->action == "SET_LOG_LEVEL") {
            Proxy::Log::Level newLevel = parseLogLevel(command->argument);
            Proxy::Log::setLevel(newLevel);
            controlServer.respond("OK: Log level updated");
        } else if (command->action == "RELOAD_CONFIG") {
            auto freshConfig = Core::Config::Configuration::fromFile(m_configPath);
            m_handler->onConfigReloaded(freshConfig);
            controlServer.respond("OK: Configuration reloaded");
        }
    }
}
```

- **Why It Should Change**: Restarting pipeline processes to adjust log levels or update filter routes drops in-flight messages and disrupts upstream publishers.
- **Benefit**: Zero-downtime reconfiguration, live debugging during production incidents, and elastic routing updates.

---

## 4. Quality Engineering, Fuzzing & Performance Guardrails

### 4.1 Continuous Fuzz Testing (libFuzzer Targets)

#### What Should Change
- Add fuzzing targets in `test/fuzz/` compiling with `-fsanitize=fuzzer,address,undefined`.
- Continuously feed mutated, malformed byte streams into deserializers, framing decoders, and envelope parsers.

#### Pseudocode Implementation

```cpp
// test/fuzz/FuzzEnvelopeDecoder.cpp
#include "backend/message/EnvelopeHeader.hpp"
#include "core/serialization/json/JsonDeserializer.hpp"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < sizeof(Backend::EnvelopeHeader)) {
        return 0; // Not enough data for header
    }

    auto spanData = Common::Compat::span<const std::byte>(
        reinterpret_cast<const std::byte*>(data), size
    );

    // 1. Fuzz envelope header validation
    Backend::MessageView view;
    if (!Backend::parseEnvelope(spanData, view)) {
        return 0;
    }

    // 2. Fuzz underlying serializer with parsed payload
    try {
        Core::Serialization::JsonDeserializer deserializer;
        deserializer.deserialize(view.payload());
    } catch (...) {
        // Handled exceptions are valid, unhandled crashes/buffer overflows fail the fuzzer
    }

    return 0;
}
```

- **Why It Should Change**: Handlers parse arbitrary external byte payloads. Unchecked edge cases or integer overflows can lead to remote crashes or buffer overrun exploits.
- **Benefit**: Discovery of edge-case crashes before release, robust defensive engineering against malicious inputs, and hardened memory parsing.

---

### 4.2 Automated Performance Baselines & Latency Regression Gates

#### What Should Change
- Wire benchmark executions (`benchmark/`) directly into CI pipelines.
- Generate machine-readable JSON metrics and fail CI jobs when performance regressions exceed acceptable margins.

#### CI Regression Gate Script (`scripts/verify_benchmarks.py`)

```python
import json, sys

def verify_performance(baseline_path, current_path, max_regression_pct=5.0):
    with open(baseline_path) as f: baseline = json.load(f)
    with open(current_path) as f: current = json.load(f)

    for bench in current["benchmarks"]:
        name = bench["name"]
        curr_p99 = bench["p99_latency_ns"]
        base_p99 = baseline[name]["p99_latency_ns"]

        regression = ((curr_p99 - base_p99) / base_p99) * 100.0
        if regression > max_regression_pct:
            print(f"FAILED: {name} regressed by {regression:.2f}% (p99: {curr_p99}ns vs baseline: {base_p99}ns)")
            sys.exit(1)

    print("All benchmark assertions passed.")

if __name__ == "__main__":
    verify_performance(sys.argv[1], sys.argv[2])
```

- **Why It Should Change**: High-performance software can suffer unnoticed micro-regressions from subtle changes like extra copies, atomics, or cache thrashing.
- **Benefit**: Automated performance enforcement, prevention of performance degradation, and deterministic latency tracking across PRs.

---

## 5. Cloud-Native Deployment & Orchestration

### 5.1 Kubernetes Operator & Helm Packaging

#### What Should Change
- Provide a Kubernetes Custom Resource Definition (`ProxyPipeline`) and Helm chart.
- The operator automatically provisions multi-container Pods configured with shared memory (`/dev/shm`) mounts and mapped IPC namespaces.

#### Declarative CRD Manifest (`deploy/crd/proxy-pipeline.yaml`)

```yaml
apiVersion: proxy.engineering/v1alpha1
kind: ProxyPipeline
metadata:
  name: market-data-pipeline
  namespace: production
spec:
  backend: shm
  sharedMemory:
    sizeLimit: "2Gi"
  nodes:
    - name: socket-ingress
      image: proxy/socket_ingress_handler:latest
      outputs:
        - channel: "raw-orders"
    - name: xml-validator
      image: proxy/xml_verification_handler:latest
      inputs:
        - channel: "raw-orders"
      outputs:
        - channel: "validated-orders"
      deadLetterQueue:
        channel: "rejected-orders"
    - name: storage-sink
      image: proxy/file_sink_handler:latest
      inputs:
        - channel: "validated-orders"
```

- **Why It Should Change**: Deploying multi-process shared-memory chains on Kubernetes requires intricate, verbose Pod configurations with manual volume mappings and shared IPC flags.
- **Benefit**: Declarative GitOps deployments, native cloud orchestration, automatic self-healing, and easy cluster scalability.

---

## 6. C++ Safety, Concurrency & Type-System Improvements (Insights from Rust Port)

Porting `core` and `backend/interface` to Rust highlighted several areas where the C++ codebase relies on runtime conventions that can be enforced at compile time.

### 6.1 `const`-Correctness for Concurrent Handler & Egress Paths

#### What Should Change
1. **Mark `IHandler` ingress/periodic callbacks `const`**:
   In Rust, `Handler::on_configure(&mut self, ...)` transitions to `Arc<dyn Handler>` where `on_message_received(&self, ...)`, `on_batch_received(&self, ...)`, and `step(&self)` take `&self`, forcing any post-configuration mutable state to use `std::atomic` or `Mutex` at compile time. In C++, `IHandler::onMessageReceived`, `onBatchReceived`, and `step` are non-`const`, so unsynchronized member mutations compile silently and rely on `execution.serialize_handler_access` as a runtime safety net.
2. **Mark `IOutputChannel::send`, `sendWithStatus`, and `sendBatch` `const`**:
   Multiple worker threads invoke `IOutputChannel::send()` concurrently (e.g. `ThreadPoolStrategy`). Making these methods `const` in `backend/interface/include/backend/channel/IOutputChannel.hpp` makes thread-safe internal synchronization explicit in the interface contract.

### 6.2 Exclusive Poller Ownership of `IInputChannel`

#### What Should Change
- Currently, `IBackend` owns `ChannelRegistry`, which stores `std::unique_ptr<IInputChannel>` and hands out non-owning `Borrow<IInputChannel>` / `ObserverPtr` references to strategies.
- In Rust, `HandlerRunner` moves each `Box<dyn InputChannel>` by value into its dedicated poller thread, guaranteeing single-thread ingress ownership at compile time with zero locking.
- **Proposal**: Transfer ownership (or unique move handles) of `IInputChannel` instances directly to the active `IExecutionStrategy` during `start()`, keeping `ChannelRegistry` focused on backpressure/topology wiring rather than retaining shared lifetimes.

### 6.3 Endian-Safe Wire Types & "Parse, Don't Validate" in `EnvelopeHeader` / `MessageView`

#### What Should Change
- `Backend::EnvelopeHeader` (`backend/interface/include/backend/message/EnvelopeHeader.hpp`) currently stores raw `std::uint16_t` / `std::uint32_t` / `std::uint64_t` fields under `#pragma pack(push, 1)`, relying on manual `ntoh*`/`hton*` conversions inside `MessageView::from()` and `writeEnvelopeHeader()`.
- `Backend::MessageView` exposes public constructors that allow constructing an unvalidated view from arbitrary spans.
- **Proposal**: Wrap big-endian wire fields in small `be_u16` / `be_u32` / `be_u64` value types (analogous to Rust's `zerocopy::U16<NetworkEndian>`) and restrict `MessageView` construction to `MessageView::from()` (enveloped) and an explicit `MessageView::fromRaw()` factory (raw leased payloads).
