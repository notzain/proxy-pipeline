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
        +step() void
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
- **How It Works**: An I/O poller thread drains batches of messages from input channels and dispatches them across a pre-allocated pool of worker threads via lock-free queues (`Common::Queue::SpscQueue`).
- **Use Cases**:
  - Heavy CPU-bound workloads, such as `XmlVerificationHandler` or cryptographic signature checking.
- **Tuning**: Configured via `execution.threads` (defaults to hardware concurrency).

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
        Queue[SpscQueue / BoundedMpmcQueue]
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
3. **Queue Draining**: In-flight messages in lock-free queues are processed and output channels flushed before worker threads are joined.
4. **Channel Unlinking**: Destructors run deterministically on process exit, ensuring shared memory files (`/dev/shm`) and Unix domain sockets (`/tmp/*.sock`) are unlinked cleanly.

