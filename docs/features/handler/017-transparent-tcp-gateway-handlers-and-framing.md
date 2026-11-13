# Feature 017: Transparent TCP Gateway Handlers with Stream Framing & Indistinguishable Egress

## 1. Overview & Problem Statement

Modern messaging architectures need to bridge external TCP clients (and TLS streams) to high-speed internal inter-process messaging fabrics (such as `backend/shm` or `backend/inproc`).

Key requirements:
1. **Separation of Concerns**: The IPC fabric (`shm`, `uds`) should not be replaced by a slow, point-to-point TCP backend. Instead, dedicated **gateway handlers** (`tcp_ingress_handler` and `tcp_egress_handler`) act as edge bridges.
2. **Deterministic Stream Framing**: TCP is an unbroken byte stream without message boundaries. The gateway must provide reliable stream framing (length-prefixed, delimiter-based, or raw passthrough) that handles fragmentation and packet coalescing.
3. **Indistinguishable Egress (Wire-Format Transparency)**: From the downstream listener's point of view, packets emerging from `tcp_egress_handler` must be **indistinguishable** from those sent by the original client. The internal Proxy infrastructure (SHM headers, trace IDs, envelopes) must remain completely invisible to the external listener.

---

## 2. Architecture & Data Flow

```
[ External TCP Client ]
       │  Sends raw stream: e.g. [4-byte Len][Payload] or [Text Line\n]
       ▼
┌────────────────────────────────────────────────────────────────────────┐
│ tcp_ingress_handler                                                    │
│  - Accepts TCP / TLS connection                                        │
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
│  - Emits wire-identical frames to downstream TCP / TLS endpoint        │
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

- [ ] **Phase 1: Stream Framing Core & Unit Tests** (`core/include/core/net/framing/`, `core/src/net/framing/`)
  - [ ] Define `IFramingParser` and `IFramingEncoder` interfaces.
  - [ ] Implement `LengthFramingParser` / `LengthFramingEncoder` supporting configurable endianness and width.
  - [ ] Implement `DelimiterFramingParser` / `DelimiterFramingEncoder`.
  - [ ] Implement `RawChunkFramingParser` / `RawChunkFramingEncoder`.
  - [ ] Comprehensive unit tests verifying partial chunk assembly, fragmentation, and coalesced frames.
- [ ] **Phase 2: TCP Channel Abstractions (`Core::Net`)**
  - [ ] Implement `TcpInputChannel` (listening/accepting, non-blocking polling, frame accumulation).
  - [ ] Implement `TcpOutputChannel` (connecting/sending with framing encoder).
  - [ ] Channel unit and integration tests.
- [ ] **Phase 3: `tcp_ingress_handler` Implementation** (`handler/tcp_ingress_handler/`)
  - [ ] Implement `TcpIngressHandler` inheriting from `Core::Handler::SourceHandler`.
  - [ ] Support configuration for host, port, framing mode, buffer sizes.
  - [ ] Register with `proxy_add_handler_all_backends()`.
- [ ] **Phase 4: `tcp_egress_handler` Implementation** (`handler/tcp_egress_handler/`)
  - [ ] Implement `TcpEgressHandler` inheriting from `Core::Handler::SinkHandler`.
  - [ ] Implement transparent frame reconstruction ensuring bit-for-bit wire parity.
  - [ ] Register with `proxy_add_handler_all_backends()`.
- [ ] **Phase 5: End-to-End Pipeline Verification**
  - [ ] Multi-hop chain test: Client -> `tcp_ingress` -> SHM -> `tcp_egress` -> Server.
  - [ ] Verify wire output is indistinguishable from direct connection.
