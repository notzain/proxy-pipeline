# Concurrency Models & Lifecycle Supervision

## 1. Overview & Problem Statement
In message-driven pipelines, workloads exhibit vastly different execution characteristics:
- Some handlers are **I/O bound** (e.g. socket ingress/egress, file polling).
- Some handlers are **CPU bound** (e.g. XML schema verification via libxml2, complex order matching).
- Other handlers are **strictly ordered** (e.g. sequence-number generators, audit loggers).

Hardcoding thread loops or concurrency models directly inside handler classes leads to rigid, untestable code. The Proxy architecture resolves this by separating the **business processing contract** (`IHandler`) from the **concurrency execution strategy** (`IExecutionStrategy`), all managed under the supervision of `HandlerRunner`.

---

## 2. Architecture: HandlerRunner & Execution Strategies

```mermaid
classDiagram
    class IHandler {
        <<interface>>
        +configure(config) bool
        +onMessageReceived(channel, message) MessageResult
        +onBatchReceived(channel, messages, outResults) void
        +step() StepAction
    }

    class HandlerRunner {
        -handler IHandler&
        -strategy unique_ptr~IExecutionStrategy~
        -metricsRegistry MetricsRegistry
        +start() void
        +startAsync() void
        +stop() void
        +wait() void
    }

    class IExecutionStrategy {
        <<interface>>
        +start(task) void
        +stop() void
        +wait() void
    }

    class SequentialStrategy {
        +start(task) void
    }

    class DedicatedThreadStrategy {
        +start(task) void
    }

    class ThreadPoolStrategy {
        +start(task) void
    }

    HandlerRunner o-- IHandler
    HandlerRunner o-- IExecutionStrategy
    IExecutionStrategy <|-- SequentialStrategy
    IExecutionStrategy <|-- DedicatedThreadStrategy
    IExecutionStrategy <|-- ThreadPoolStrategy
```

---

## 3. Concurrency Execution Models

### 1. `SequentialStrategy` (`execution.model = "sequential"`)
- **How It Works**: A single thread polls input channels in round-robin sequence and immediately executes `onMessageReceived` / `onBatchReceived` synchronously.
- **Use Cases**:
  - Deterministic unit and integration testing.
  - Interactive simulation where execution proceeds packet-by-packet.
  - Low-throughput strictly ordered pipelines.
- **Advantages**: Zero synchronization overhead, completely deterministic, zero cache-line invalidation between worker threads.

### 2. `DedicatedThreadStrategy` (`execution.model = "dedicated"`)
- **How It Works**: Spawns an independent OS thread (using `Common::Compat::jthread`) for each registered `IInputChannel`.
- **Use Cases**:
  - Ingress and egress gateways where separate network interfaces or shared memory rings must be drained concurrently without blocking one another.
- **Advantages**: Eliminates channel cross-talk; a slow or bursty channel cannot starve other channels.

### 3. `ThreadPoolStrategy` (`execution.model = "thread_pool"`)
- **How It Works**: Per-channel I/O poller threads drain batches of `IngressFrame`s from input channels and enqueue them into pre-allocated lock-free queues (`Common::Queue::BlockingConcurrentQueue<Backend::IngressFrame>`) using explicit `ProducerToken`s. A pool of worker threads drains batches with explicit `ConsumerToken`s into persistent 64-frame worker arrays.
- **Use Cases**:
  - Heavy CPU-bound workloads, such as `XmlVerificationHandler` or cryptographic signature checking.
- **Tuning**: Configured via `execution.threads` (defaults to hardware concurrency) and `strictFifo` (shared work-stealing queue vs. per-worker flow-hashed queues).

---

## 4. Backpressure Signaling & Ingress Flow Control

When downstream consumer workers or output transport channels experience processing bottlenecks or network congestion, queues naturally fill up. To prevent unconstrained memory growth, unpredictable latency spikes, or mid-pipeline drops, the concurrency runtime coordinates flow control across channels and queues.

```mermaid
flowchart LR
    subgraph Ingress [Input Transport]
        Socket[Socket / IPC Channel]
    end

    subgraph Runtime [Execution Strategy]
        Poller[Poller Thread]
        Queue[BlockingConcurrentQueue]
        FC[FlowController<br/>High: 80%, Low: 50%]
        Worker[Worker Threads]
    end

    subgraph Egress [Output Transport]
        OutChan[IOutputChannel]
    end

    Socket -->|receiveBatch| Poller
    Poller -->|tryPush| Queue
    Queue -.->|occupancy query| FC
    FC -.->|HighWatermarkReached| Poller
    Poller -.->|pauseIngress| Socket
    Queue -->|drainBatch| Worker
    Worker -->|sendWithStatus| OutChan
    FC -.->|LowWatermarkReached| Poller
    Poller -.->|resumeIngress| Socket
```

### Flow Control Principles:
1. **Dual-Threshold Hysteresis (`Common::Net::FlowController`)**:
   - **High Watermark (Default 80%)**: Triggers backpressure. Poller suspends ingestion on upstream channels (`pauseIngress()`).
   - **Low Watermark (Default 50%)**: Clears backpressure. Poller resumes ingestion (`resumeIngress()`).
   - Hysteresis avoids rapid toggling (chattering) between paused and flowing states, allowing worker threads to batch-drain substantial queue segments.
2. **Transport Boundary Backpressure**:
   - On reliable transports (TCP, Unix Domain Sockets, Shared Memory IPC), pausing ingress directly stalls the sender without dropping packets (e.g. shrinking TCP window to `Win=0`, or halting SHM slot acquisition).
   - On datagram transports (UDP), pausing ingress shifts drops to the OS socket buffer boundary (`SO_RCVBUF`), eliminating wasted CPU and cache on partial processing of doomed packets.
3. **Rich Status Propagation (`Backend::ChannelSendStatus`)**:
   - `sendWithStatus()` on `IOutputChannel` returns `Success`, `HighWatermarkReached`, `QueueFull`, or `FatalError`.
   - Downstream saturation signals are bubbled up to `IHandler` to pause ingress across all bound input channels (`pauseAllIngress()`).

### Why Ingress Backpressure is Critical: Core Benefits & Trade-offs

In any queuing pipeline where arrival rate ($\lambda$) temporarily or permanently exceeds service rate ($\mu$), unmanaged queues either expand until out-of-memory (OOM) crashes occur, or silently drop packets mid-pipeline. While external clients (particularly over lossy protocols like raw UDP) may continue transmitting regardless of receiver state, pushing backpressure all the way to **ingress** provides fundamental architectural guarantees:

#### 1. Eliminating "Zombie" Work (CPU & Cache Starvation)
- **Without Ingress Backpressure**: Dropping occurs late in the pipeline (e.g. at step 3 or 4 when writing to a saturated shared-memory ring or database sink). The CPU has already incurred system call overhead, memory copies, binary framing parsing, XML/JSON schema validation, and heap allocations on a packet that is ultimately discarded.
- **With Ingress Backpressure**: When downstream queues reach high watermarks, ingress immediately pauses. For UDP, drops occur strictly at the OS socket receive buffer (`SO_RCVBUF`). The CPU spends zero cycles parsing or validating doomed packets, leaving 100% of CPU and cache capacity available to drain in-flight, valid messages.

#### 2. Preserving Pipeline Data Consistency & Transaction Boundaries
- In multi-handler chains, messages often trigger stateful side effects (updating sequence counters, order state tables, deduplication caches, or audit indices).
- Late pipeline drops leave the system in an inconsistent state: handler $A$ records the sequence advance, but handler $B$ never dispatches it.
- Ingress backpressure guarantees **all-or-nothing processing**: once a message successfully enters the pipeline from ingress, downstream capacity is reserved to ensure it reaches completion.

#### 3. Absorbing Microbursts with Zero Drops (The Time Dimension)
- Real-world high-throughput traffic is characteristically bursty (e.g. microbursts of 200k msg/s over 10 ms vs. an average processing capacity of 50k msg/s).
- Rather than immediately dropping packets internally when a worker falls momentarily behind, ingress backpressure pauses channel polling for a few milliseconds.
- The operating system kernel socket buffer (`SO_RCVBUF`, e.g. 8–16 MB) or network interface ring absorbs the microburst. Once worker threads drain past the low watermark (50%), ingress resumes and empties the kernel buffer, resulting in **zero dropped packets** and only a transient, microsecond-level latency bump.

#### 4. Physical Sender Throttling on Reliable Transports
- On reliable transports—such as TCP sockets, Unix Domain Sockets (`backend-uds`), or Shared Memory IPC (`backend-shm`):
  - Ingress pause shrinks the **TCP Receive Window (`Win=0`)**, physically halting the sender's kernel transmit buffer.
  - On shared memory or UDS, the upstream handler process blocks on futex wait or yields its timeslice.
  - Backpressure travels in reverse across the entire process chain, achieving **deterministic, 100% zero-drop streaming**.

| Metric | Without Backpressure | With Ingress Backpressure |
| :--- | :--- | :--- |
| **Microbursts (< 50ms)** | Packets drop immediately when internal queue hits 100% | **Zero drops** (absorbed cleanly by OS socket buffer / queue hysteresis) |
| **Sustained Overload (UDP)** | Packets processed, validated, then dropped late (wasted CPU/cache) | Dropped at kernel boundary before consuming CPU cycles |
| **Sustained Overload (TCP/SHM)** | Memory exhaustion (OOM) or uncoordinated drop | **Zero drops** (sender is physically throttled via flow control) |
| **Pipeline Consistency** | Partial processing and broken sequence state | All-or-nothing: messages entering the pipeline are guaranteed to finish |

---

## 5. Signal Safety & Graceful Shutdown

Handling operating system termination signals (`SIGINT`, `SIGTERM`) cleanly in multi-threaded C++ applications is notoriously tricky:
- Performing non-async-signal-safe operations (such as acquiring mutexes, heap allocations, or socket flushes) inside a signal handler causes deadlocks or undefined behavior.

### Proxy Shutdown Protocol
```mermaid
sequenceDiagram
    autonumber
    actor OS as Operating System / Kernel
    participant SigManager as PosixSignalManager (RAII & Ownership)
    participant SigHandler as Async-Signal Handler (C-style)
    participant AtomicFlag as Signal Pipe / Atomic Flag
    participant Runner as HandlerRunner Event Loop
    participant Strat as Execution Strategy
    participant Channels as Input & Output Channels

    Note over Runner,SigManager: HandlerRunner acquires PosixSignalManager::acquire(this)
    OS->>SigHandler: SIGINT / SIGTERM
    Note over SigHandler: Async-Signal-Safe write to self-pipe<br/>or atomic stop_source request
    SigHandler-->>AtomicFlag: request_stop() / isShutdownRequested()
    AtomicFlag-->>Runner: Wakes up poller (poll / futex wake)
    Runner->>Strat: stop()
    Strat->>Channels: Drain in-flight queues & flush pending buffers
    Strat-->>Runner: Threads joined cleanly
    Note over Runner,SigManager: PosixSignalManager::release(this) restores previous sigaction
    Runner-->>OS: Process exits with code 0
```

1. **Async-Signal-Safe Signal Handler & Ownership (`PosixSignalManager`)**:
   - Decoupled into `Core::Handler::PosixSignalManager`, ensuring exclusive ownership so only one active runner or lifecycle manager installs signal handlers at a time.
   - Restores previous signal actions upon release.
   - Installs a POSIX signal handler that exclusively sets an atomic stop flag or writes a single byte to an async-signal-safe self-pipe.
2. **Cooperative Interruption (`Common::Compat::stop_token`)**: Polling loops monitor `stop_token::stop_requested()` and `PosixSignalManager::isShutdownRequested()`. When signaled, pollers terminate immediately without lingering in blocking system calls.
3. **Ordered Queue Draining (`ThreadPoolStrategy`)**: On shutdown, `ThreadPoolStrategy::wait()` joins all ingress poller threads (`m_channelThreads`) *before* calling `request_stop()` on `m_workerThreads`, ensuring no poller can enqueue a final batch after workers have exited their drain loop.
4. **Channel Cleanup & SHM Persistence**: Destructors close sockets and unlink Unix domain sockets (`/tmp/*.sock`) cleanly, while shared memory ring files (`/dev/shm`) remain intact across restarts so restarted consumers can drain queued and unsettled in-flight messages.

