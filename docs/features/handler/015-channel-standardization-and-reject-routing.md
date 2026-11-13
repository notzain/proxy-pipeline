# 015 - Standardized Channel Topology & Automatic Reject Routing

## Overview & Problem Statement

Prior to this architecture update, handler channel routing and DLQ / error handling exhibited several significant friction points:
1. **Inconsistent Channel Cardinality Definitions**: Some handlers expected scalar keys (`channel.input`, `order.input_channel`, `split.input_channel`), while others used comma-separated strings (`split.output_channels`, `gather.input_channels`), and others expected structured JSON arrays (`merge.input_channels`). This introduced boilerplate in handler implementations and subtle configuration mismatches.
2. **Repetitive Top-Level Transport Configurations**: In pipeline definitions (`chains/*.toml`), channel properties had to be declared repeatedly using awkward dot-delimited string keys such as `"channel.file_ingress_pipe.path" = "/tmp/watch/..."`.
3. **Channel Wiring Boilerplate in Handlers**: Handlers repeatedly reimplemented channel lookups, binding via `backend().channels().bindInput(...)` and `backend().channels().connect(...)`, as well as error checking for missing or excess channels.
4. **Manual & Blocking DLQ / Reject Routing**: Handling dropped or invalid packets (e.g. schema invalidity, routing drop, business rule rejection) required manual checks, manual channel lookups, and risked head-of-line blocking or backpressure stalls when downstream queues filled up.

This feature standardizes:
- **Topological Base Classes**: `PipelineHandler` (1 in, 1 out), `SinkHandler` (1 in, 0 out), `SourceHandler` (0 in, 1 out), `FanInHandler` (N in, 1 out), and `FanOutHandler` (1 in, N out).
- **Universal Channel Standard**: All handlers configure channels via `input_channels = [...]` and `output_channels = [...]` as string arrays.
- **Dedicated TOML `[channels.<name>]` Tables**: Eliminates duplicate channel definitions.
- **Automatic, Non-Blocking Reject / DLQ Channel**: `IHandler::processBatch` automatically routes any `Backend::Dropped` message to an optional `reject_channel` using non-blocking eviction (`sendWithStatus`) and drops with telemetry increment when full.
- **Visual Builder Integration**: Visual distinction with diamond reject sockets and standardized array schemas.

---

## Architecture & How It Works

### 1. Topological Class Hierarchy & Channel Binding

```mermaid
classDiagram
    class IHandler {
        +configure(config: Configuration) bool
        +processBatch(...) void
        +rejectChannel() ObserverPtr~IOutputChannel~
        #configureChannels(config: Configuration) bool*
        #onConfigure(config: Configuration) bool*
    }

    class PipelineHandler {
        +inputChannel() IInputChannel&
        +outputChannel() IOutputChannel&
        #configureChannels(config) bool
    }

    class SinkHandler {
        +inputChannel() IInputChannel&
        #configureChannels(config) bool
    }

    class SourceHandler {
        +outputChannel() IOutputChannel&
        #configureChannels(config) bool
    }

    class FanInHandler {
        +inputChannels() vector~ObserverPtr~IInputChannel~~
        +outputChannel() IOutputChannel&
        #configureChannels(config) bool
    }

    class FanOutHandler {
        +inputChannel() IInputChannel&
        +outputChannels() vector~ObserverPtr~IOutputChannel~~
        #configureChannels(config) bool
    }

    IHandler <|-- PipelineHandler
    IHandler <|-- SinkHandler
    IHandler <|-- SourceHandler
    IHandler <|-- FanInHandler
    IHandler <|-- FanOutHandler
    PipelineHandler <|-- XmlVerificationHandler
    PipelineHandler <|-- OrderValidationHandler
    SinkHandler <|-- PrintHandler
    SinkHandler <|-- DummyReceiveHandler
    SourceHandler <|-- DummySendHandler
    FanInHandler <|-- MergeHandler
    FanInHandler <|-- GatherHandler
    FanOutHandler <|-- SplitHandler
    FanOutHandler <|-- ScatterHandler
```

### 2. Automatic Non-Blocking Reject Routing Flow

```mermaid
sequenceDiagram
    autonumber
    participant Input as IInputChannel
    participant Runner as HandlerRunner
    participant Handler as IHandler::processBatch
    participant Output as IOutputChannel
    participant Reject as Reject / DLQ Channel

    Runner->>Input: poll()
    Input-->>Runner: batch of messages
    Runner->>Handler: processBatch(messages)
    Handler->>Handler: onBatchReceived(messages, results)
    
    alt Message Accepted (Forwarded)
        Handler->>Output: sendBatch(validMessages)
    else Message Dropped (Rejected)
        opt Reject Channel Configured
            Handler->>Reject: sendWithStatus(droppedMessage)
            alt Queue Full / Backpressure
                Reject-->>Handler: SendStatus::Full
                Handler->>Handler: Increment dlq_overflow_dropped_total counter
            else Succeeded
                Reject-->>Handler: SendStatus::Success
            end
        end
    end
```

---

## Design Decisions

1. **Non-Blocking Reject Delivery (`sendWithStatus`)**:
   - Rejections and dead-letter payloads must never stall the primary processing pipeline. If the reject channel buffer overflows, the message is dropped and `dlq_overflow_dropped_total` is incremented.
2. **Channel Normalization & Separation of Concerns**:
   - In TOML, transport connection parameters belong under `[channels.<name>]` (e.g. `path`, `host`, `port`), while handler instances only declare channel bindings (`input_channels`, `output_channels`, `reject_channel`).
3. **No Backwards-Compatibility Shims**:
   - In compliance with alpha guidelines (`AGENTS.md` Section 6), all base handlers and schema ports strictly standardize on string arrays for channel lists.

---

## Concrete Configuration Example

```toml
backend = "file"

[channels.orders_in]
path = "/tmp/watch/orders_in"

[channels.orders_out]
path = "/tmp/watch/orders_out"

[channels.orders_dlq]
path = "/tmp/watch/orders_dlq"

[[handlers]]
name = "validator"
type = "xml_verification_handler"
input_channels = ["orders_in"]
output_channels = ["orders_out"]
reject_channel = "orders_dlq"
[handlers.config]
"xml.xsd_path" = "chains/order.xsd"
```

---

## Verification & Tasks Checklist

- [x] Implement `m_rejectChannel` and automated non-blocking routing in `IHandler::processBatch`.
- [x] Create topological base classes in `core/include/core/handler/` (`PipelineHandler`, `SinkHandler`, `SourceHandler`, `FanInHandler`, `FanOutHandler`).
- [x] Migrate concrete handlers:
  - [x] `XmlVerificationHandler` -> `PipelineHandler`
  - [x] `OrderValidationHandler` -> `PipelineHandler`
  - [x] `PrintHandler`, `DummyReceiveHandler` -> `SinkHandler`
  - [x] `DummySendHandler` -> `SourceHandler`
  - [x] `MergeHandler`, `GatherHandler` -> `FanInHandler`
  - [x] `SplitHandler`, `ScatterHandler` -> `FanOutHandler`
- [x] Modernize `scripts/proxy_runner/config.py` to support `[channels.<name>]` mapping and `reject_channel`.
- [x] Update `schema_validator.py` and `topology.py` for `reject_channel` output edges.
- [x] Modernize visual builder UI styling with diamond reject port sockets.
- [x] Verify complete Catch2 test suite (138 test cases, 122,397 assertions pass).
- [x] Verify complete Python test suite (39 tests pass).
