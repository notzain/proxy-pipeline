# Feature 017: Transparent TCP Gateway Handlers with Stream Framing & Indistinguishable Egress

## 1. Overview & Problem Statement

Modern messaging architectures need to bridge external TCP clients to high-speed internal inter-process messaging fabrics (such as `backend/shm` or `backend/inproc`).

Key requirements:
1. **Separation of Concerns**: The IPC fabric (`shm`, `uds`) should not be replaced by a slow, point-to-point TCP backend. Instead, dedicated **gateway handlers** (`tcp_ingress_handler` and `tcp_egress_handler`) act as edge bridges.
2. **Deterministic Stream Framing**: TCP is an unbroken byte stream without message boundaries. The gateway must provide reliable stream framing (length-prefixed, delimiter-based, or raw passthrough) that handles fragmentation and packet coalescing.
3. **Indistinguishable Egress (Wire-Format Transparency)**: From the downstream listener's point of view, packets emerging from `tcp_egress_handler` must be **indistinguishable** from those sent by the original client. The internal Proxy infrastructure (SHM headers, trace IDs, envelopes) must remain completely invisible to the external listener.

> [!NOTE]
> This feature delivers raw TCP transport and framing. TLS 1.3 encryption (OpenSSL / session certificates) will be introduced in a dedicated future feature to keep cryptographic dependencies cleanly separated from core framing logic.

---

## 2. Architecture & Data Flow

```
[ External TCP Client ]
       │  Sends raw stream: e.g. [4-byte Len][Payload] or [Text Line\n]
       ▼
┌────────────────────────────────────────────────────────────────────────┐
│ tcp_ingress_handler                                                    │
│  - Accepts TCP connection                                              │
│  - Accumulates stream into Core::Net::Framing engine                   │
│  - Emits discrete Backend::Message into internal pipeline              │
└───────────────────────────────────┬────────────────────────────────────┘
                                    │ (Internal SHM IPC Fabric)
                                    ▼
┌────────────────────────────────────────────────────────────────────────┐
│ Intermediate Handlers (Validation / Inspection / Logging / Auditing)   │
│  - XML Verification, Order Routing, DLQ filtering                      │
│  - Preserves exact wire payload bytes intact                           │
└───────────────────────────────────┬────────────────────────────────────┘
                                    │ (Internal SHM IPC Fabric)
                                    ▼
┌────────────────────────────────────────────────────────────────────────┐
│ tcp_egress_handler                                                     │
│  - Receives discrete Backend::Message from internal pipeline           │
│  - Strips internal Proxy metadata                                      │
│  - Emits wire-identical frames to downstream TCP endpoint              │
└───────────────────────────────────┬────────────────────────────────────┘
       │  Receives wire-identical frames (Bit-for-bit identical)
       ▼
[ External TCP Listener / Server ]
```

---

## 3. Stream Framing Engine (`Core::Net::Framing`)

The framing engine supports three modes:
1. **`raw` (Streaming Passthrough)**: No boundary framing; raw chunks are forwarded immediately. Ideal for pure L4 proxying.
2. **`length_prefixed`**:
   - Length field width: 1, 2, 4, or 8 bytes (default: 4).
   - Endianness: `big` (network) or `little` (native).
   - Configurable prefix inclusion (`length_includes_prefix`).
3. **`delimiter`**:
   - Delimiter pattern (e.g. `\n`, `\r\n`, `\0`, or custom hex like `0x01`).
   - Configurable delimiter stripping/restoration.

---

## 4. Phased Implementation Roadmap

- [x] **Phase 1: Stream Framing Core & Unit Tests** (`core/include/core/net/framing/`, `core/src/net/framing/`)
  - [x] Define `IFramingParser` and `IFramingEncoder` interfaces.
  - [x] Implement `LengthFramingParser` / `LengthFramingEncoder` supporting configurable endianness and width.
  - [x] Implement `DelimiterFramingParser` / `DelimiterFramingEncoder`.
  - [x] Implement `RawChunkFramingParser` / `RawChunkFramingEncoder`.
  - [x] Comprehensive unit tests verifying partial chunk assembly, fragmentation, and coalesced frames (`test/TestFramingEngine.cpp`).
- [x] **Phase 2: TCP Channel Abstractions (`Core::Net`)**
  - [x] Implement `TcpMetadata` with reflection traits and envelope preamble packing.
  - [x] Implement `TcpInputChannel` (listening/accepting, non-blocking polling, frame accumulation, self-healing).
  - [x] Implement `TcpOutputChannel` (connecting/sending with framing encoder and auto-reconnect resilience).
  - [x] Channel unit and integration tests (`test/TestTcpChannels.cpp`).
- [x] **Phase 3: `tcp_ingress_handler` Implementation** (`handler/tcp_ingress_handler/`)
  - [x] Implement `TcpIngressHandler` inheriting from `Core::Handler::SourceHandler`.
  - [x] Support configuration for host, port, framing mode, buffer sizes.
  - [x] Refactor `HandlerProtocol` to an open, extensible value-type struct (`Core::Handler::Protocols`).
  - [x] Register with `proxy_add_handler_all_backends()`.
  - [x] Integration test verifying end-to-end TCP packet ingress to internal pipeline (`test/TestTcpIngressHandler.cpp`).
- [x] **Phase 4: `tcp_egress_handler` Implementation** (`handler/tcp_egress_handler/`)
  - [x] Implement `TcpEgressHandler` inheriting from `Core::Handler::SinkHandler`.
  - [x] Implement transparent frame reconstruction ensuring bit-for-bit wire parity.
  - [x] Register with `proxy_add_handler_all_backends()`.
  - [x] End-to-end transparent gateway test (`test/TestTransparentTcpGateway.cpp`).
- [x] **Phase 5: End-to-End Pipeline Verification & Tooling Integration**
  - [x] Multi-hop chain test: Client -> `tcp_ingress` -> internal bus -> `tcp_egress` -> Server.
  - [x] Verify wire output is 100% bit-for-bit indistinguishable from direct client connection with zero leaked internal headers.
  - [x] Python runner schema validation passes for both `tcp_ingress_handler` and `tcp_egress_handler`.
  - [x] Declarative chain orchestration example created in `chains/example_tcp_transparent_chain.toml`.
