# 022: Backpressure Signaling & Ingress Flow Control

## 1. Overview & Problem Statement

### The Problem
In streaming pipeline architectures with decoupled handlers, producers and consumers frequently run at asymmetric speeds. An upstream transport or fast processing stage (such as raw UDP ingestion or shared-memory IPC) can produce messages significantly faster than a downstream bottleneck stage (such as cryptographic verification, XML schema validation, disk writes, or slow downstream networks) can process or transmit them.

Without explicit backpressure signaling across channels:
1. **Unbounded Buffering & Out-of-Memory (OOM)**: Intermediate ring buffers or message task queues expand until physical memory is exhausted, killing the pipeline process.
2. **Uncontrolled Drops Mid-Pipeline**: Queues that enforce bounded limits currently drop messages silently or return uninformative boolean failures (`send() -> false`). Messages that have already consumed CPU cycles during parsing, validation, or transformation are discarded late in the pipeline.
3. **Lack of Upstream Pushback**: Upstream input channels (`IInputChannel`) continue polling at full speed because they have no visibility into downstream saturation.
4. **Chattering / Hysteresis Oscillation**: Naive threshold mechanisms that pause at $N$ and resume at $N-1$ cause high-frequency on/off thrashing, destroying pipeline throughput and CPU branch predictors.

### The Goal
Introduce an end-to-end backpressure signaling architecture across `backend/interface`, `common/queue`, and `core/handler`:
- **Rich Channel Status**: Evolve `IOutputChannel::send()` from a binary `bool` to a strongly-typed `ChannelSendStatus` (`Success`, `HighWatermarkReached`, `QueueFull`, `FatalError`).
- **Dual-Threshold Hysteresis Flow Control**: Provide a reusable `FlowController` in `common` utilizing high-watermark (e.g. 80%) pause and low-watermark (e.g. 50%) resume semantics.
- **Ingress Coordination**: Enable `IInputChannel` to pause and resume message ingestion (`pauseIngress()`, `resumeIngress()`, `isIngressPaused()`), allowing pushback to propagate naturally to the transport protocol layer (TCP window, socket buffer, IPC ring).

---

## 2. Architecture & How It Works

```mermaid
flowchart TD
    subgraph Ingress [Ingress Stage]
        InChan[IInputChannel<br/>e.g. Socket / SHM / File]
    end

    subgraph Handler [Processing Stage]
        HRunner[HandlerRunner]
        HandlerImpl[IHandler::onMessageReceived]
    end

    subgraph Egress [Egress / Transport Stage]
        OutChan[IOutputChannel]
        Queue[SpscQueue / BoundedMpmcQueue<br/>Capacity: C]
        FC[FlowController<br/>High: 80%, Low: 50%]
    end

    InChan -->|receive slot| HRunner
    HRunner -->|MessageView| HandlerImpl
    HandlerImpl -->|send payload| OutChan
    OutChan -->|push| Queue
    Queue -.->|depth query| FC
    FC -->|ChannelSendStatus| OutChan
    OutChan -->|HighWatermarkReached| HandlerImpl
    HandlerImpl -.->|pause signal| InChan
```

### Flow Control State Machine (Hysteresis)

```mermaid
stateDiagram-v2
    [*] --> Flowing: Startup (depth = 0)
    
    Flowing --> Flowing: depth < HighWatermark
    Flowing --> Paused: depth >= HighWatermark [Signal HighWatermarkReached]
    
    Paused --> Paused: depth > LowWatermark [Ingress paused]
    Paused --> Flowing: depth <= LowWatermark [Signal Flowing, Resume Ingress]
```

---

## 3. Design Decisions & Trade-offs

1. **`ChannelSendStatus` vs. Exceptions or Callbacks**:
   - *Decision*: Return a trivial, 1-byte enum `ChannelSendStatus` from `send()`.
   - *Rationale*: Zero allocation, branch-predictor friendly, and avoids throwing C++ exceptions on high-throughput critical message loops.
2. **Dual-Watermark Hysteresis (80% / 50%)**:
   - *Decision*: Separate the pause threshold from the resume threshold.
   - *Rationale*: Prevents rapid toggling between paused and resumed states (ping-pong effect), allowing the consumer thread to batch-drain a substantial chunk of the queue before waking the producer.
3. **Ingress Poller Suspension vs. Thread Sleep**:
   - *Decision*: `IInputChannel::pauseIngress()` suspends polling or masks socket event notification (`EPOLLIN`) without blocking the thread in a blind `sleep()`.
   - *Rationale*: Keeps event loops responsive to signals, control commands, and timers while cleanly shifting buffering to the kernel network buffer or IPC ring.

---

## 4. Implementation Tasks

- [x] **Phase 1: Channel Contract (`backend/interface`)**
  - [x] Define `ChannelSendStatus` enum in `backend/interface/include/backend/channel/ChannelSendStatus.hpp`.
  - [x] Update `IOutputChannel` to support `sendWithStatus()` while maintaining backwards compatibility for `send()`.
  - [x] Add `pauseIngress()`, `resumeIngress()`, and `isIngressPaused()` virtual methods to `IInputChannel`.
- [x] **Phase 2: Flow Control & Queue Primitives (`common`)**
  - [x] Implement `Common::Net::FlowController` with atomic hysteresis state, separating header and implementation.
  - [x] Add capacity and explicit-threshold watermark query helpers (`capacity()`, `occupancyRatio()`, `isHighWatermarkReached()`) to `Common::Queue::SpscQueue` and `Common::Queue::BoundedMpmcQueue`.
- [x] **Phase 3: Execution Strategy & Ingress Coordination (`core`)**
  - [x] Add `pauseAllIngress()`, `resumeAllIngress()`, and `isIngressPaused()` to `IHandler`.
  - [x] Implement backpressure support in `MockInputChannel` and `MockOutputChannel`.
  - [x] Wire watermark monitoring and automatic `pauseIngress()`/`resumeIngress()` into `ThreadPoolStrategy` channel pollers via `FlowController`.
  - [x] Add `forwardWithBackpressure()` helper on `IHandler` to automatically pause ingress on `HighWatermarkReached`.
  - [x] Equip `ShmOutputChannel` with `FlowController` and implement `sendWithStatus()` to avoid thread stalls on cross-process IPC.
  - [x] Clarify telemetry naming: introduce `ingress_backpressure_pause_events_total` and `ingress_backpressure_resume_events_total`, and rename blocking fallback metric to `queue_enqueue_blocking_fallbacks_total`.
- [x] **Phase 4: Verification & Tests (`test/`)**
  - [x] Unit tests for `FlowController` hysteresis transitions (`FlowControllerTest.cpp`).
  - [x] Unit tests for `ChannelSendStatus` properties (`ChannelSendStatusTest.cpp`).
  - [x] Unit tests for `IHandler` and `MockChannel` backpressure flow control (`BackpressureHandlerTest.cpp`).
  - [x] Multi-channel backpressure and coordination unit tests (`BackpressureHandlerTest.cpp`).
