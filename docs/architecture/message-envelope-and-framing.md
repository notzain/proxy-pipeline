# Message Framing, Provenance & Envelope Wire Format

## 1. Overview & Problem Statement

### Why It's Needed
In multi-stage distributed message pipelines, passing naked application payloads (such as raw XML or JSON text) creates severe operational hurdles:
- **Missing Origin Information**: Once an ingress handler receives a UDP datagram and forwards the XML order to a shared-memory validation worker, the original client's IP address and UDP port are lost. An egress gateway at the end of the pipeline cannot reply to the client without maintaining external state or querying a database.
- **Payload Corruption**: Without a standardized wire envelope, memory corruptions or truncated network packets are only detected deep inside business logic parsers.
- **Protocol Ambiguity**: Pipelines processing multiple simultaneous protocols (e.g. FIX, ITCH/OUCH, XML) cannot inspect protocol identity without parsing each message's internal payload.

### The Solution
The system encapsulates wire messages in a standardized, compact binary **envelope** (`EnvelopeHeader` + metadata + payload), parsed via `EnvelopeView` / `MessageView` (`Enveloped` or `Raw`) and packed via `EnvelopeEncoder`. The envelope prepends a fixed-size 22-byte header containing timestamps, protocol IDs, and an extensible metadata section (**`UdpMetadata`**) that preserves network origin across arbitrary pipeline stages. The current envelope does not contain an integrity checksum or authentication tag.

---

## 2. Binary Wire Format & Layout

An encoded `MessageEnvelope` on the wire consists of three contiguous segments:

```
+-------------------------------------------------------------------------------+
| EnvelopeHeader (Fixed 22 bytes, Big-Endian)                                   |
|   Magic: uint16_t (0x5058 - 'PX')                                             |
|   Version: uint8_t (Current = 1)                                              |
|   ProtocolId: uint8_t (Common::Types::StrongType<uint8_t, ProtocolIdTag>)     |
|   MetadataLength: uint16_t (Size of metadata section in bytes)                |
|   PayloadLength: uint64_t (Size of payload in bytes)                          |
|   TimestampNs: uint64_t (Unix epoch ingress timestamp in nanoseconds)         |
+-------------------------------------------------------------------------------+
| Metadata Block (Variable size, indicated by MetadataLength)                   |
|   e.g. UdpMetadata: IPv4/IPv6 source address, source port, destination port   |
+-------------------------------------------------------------------------------+
| Application Payload (Variable size, indicated by PayloadLength)               |
|   Raw XML text, JSON string, or binary order structure                         |
+-------------------------------------------------------------------------------+
```

---

## 3. Origin-Preserving Egress Workflow

```mermaid
sequenceDiagram
    autonumber
    actor Client as External Client (192.168.1.50:54321)
    participant Ingress as UdpIngressHandler
    participant Pipe as Internal Pipeline (SHM / InProc)
    participant Egress as UdpEgressHandler

    Client->>Ingress: UDP Datagram [Order Payload]
    Note over Ingress: Captures Client IP & Port<br/>Packs into UdpMetadata<br/>Builds MessageEnvelope
    Ingress->>Pipe: Transmits MessageEnvelope
    Note over Pipe: Handlers process payload,<br/>preserving EnvelopeHeader & Metadata intact
    Pipe->>Egress: Forwards MessageEnvelope
    Note over Egress: Unpacks UdpMetadata<br/>Recovers Client IP (192.168.1.50) & Port (54321)
    Egress->>Client: Sends UDP Reply to 192.168.1.50:54321
```

1. **Ingress Ingestion**:
   - `UdpIngressHandler` receives a datagram from a client socket.
   - It captures the sender's `SocketAddress` and packs it into `UdpMetadata`.
   - It constructs a `MessageEnvelope` (with `MetadataTraits<UdpMetadata>::protocol` = 17 / `IPPROTO_UDP`) and sends it downstream.
2. **Intermediate Pipeline Invariance & Payload Mutation**:
   - Validation handlers (e.g. `XmlVerificationHandler`) unpack the envelope into a non-owning `MessageView`.
   - Business logic inspects `messageView.payload()`.
   - If payload transformation is needed, `view.withPayload(newPayload)` generates a non-allocating rebound `MessageView` preserving protocol and metadata, which `IOutputChannel` frames on egress.
   - When forwarding valid messages, handlers invoke `m_outputChannel->send(messageView)`, passing the entire envelope with metadata unchanged.
3. **Egress Dispatch**:
   - `UdpEgressHandler` queries `message.getMetadata<UdpMetadata>()`.
   - It recovers the destination IP and port, and transmits the response payload back to the client via `m_udpOut->sendTo()`. In forward mode, `UdpEgressHandler::onBatchReceived()` vectorizes payloads using `SmallSpanBuffer` and `sendBatch()`.

---

## 4. Key Design Decisions

1. **Contiguous Single-Buffer Framing**:
   - Header, metadata, and payload reside in a single contiguous byte span. This eliminates vector-write allocations (`writev`) and allows writing entire envelopes directly into shared memory slots (`ShmSlot`) or ring buffers with a single `memcpy`.
2. **Non-Owning `MessageView`**:
   - When receiving a message, handlers receive a `MessageView` that points directly into the channel's receive buffer without heap allocation.
   - Accessors (`view.payload()`, `view.metadata()`, `view.rawBuffer()`) return lightweight `Common::Compat::span<const std::byte>` slices.
   - Strongly-typed metadata is accessed via `view.getMetadata<T>()` through traits (`MetadataTraits<T>`) using alignment-safe copies.

### 3. Open Protocol Identification & Decentralized Reflection (`MetadataCatalog`)
- Replaced fixed enum identifiers with `Common::Types::StrongType<std::uint8_t, ProtocolIdTag>` aligned with standard IANA 8-bit protocol numbers (e.g. `IPPROTO_UDP` = 17, `RawProtocol` = 0) and `MetadataTraits<T>`.
- **Decentralized Protocol Reflection (`Core::Metadata::MetadataCatalog`)**: Protocol metadata structures (e.g. `Core::Net::UdpMetadata`) register with `MetadataCatalog` via `PROXY_REGISTER_METADATA(Type)` without creating circular dependencies on handlers or scripting engines.
- **Direct Field Extraction & Dynamic Inspection**: Handlers and condition evaluators can inspect fields (`MetadataCatalog::getField(...)`) or format JSON diagnostics (`MetadataCatalog::formatJson(...)`) from raw metadata spans without full object instantiation.

### 4. Parallel Inspection Tunneling (`InspectionHeader`)
- In scatter-gather topologies (`ScatterHandler` and `GatherHandler`), parallel branches tunnel the orchestration envelope inside metadata via `InspectionHeader` (`0x50585F494E535043ULL`), preserving the original `ProtocolId` and underlying metadata intact.

### 5. Clock Domain Specification for `timestampNs`
   - The 64-bit `timestampNs` field in `EnvelopeHeader` records **nanoseconds since UNIX epoch (`std::chrono::system_clock`)**.
   - **Cross-Host and Distributed Tracing**: Because `MessageEnvelope` traverses physical network sockets (UDP, TCP) and inter-process boundaries where producer and consumer processes may run on separate hosts or containers without a shared monotonic timebase, epoch wall-clock time is required for distributed correlation and simulation replay (e.g. PCAP captures, JSON traces).
   - **Intra-Host Monotonic Latency**: For internal hop timeouts, poller deadlines, and ring buffer synchronization, channels and execution strategies strictly use `std::chrono::steady_clock` to prevent clock shifts or NTP skew from causing deadlocks or erratic timeout behavior.

## 6. Safe Framing and Receive Limits

The `EnvelopeHeader` wire format supports 64-bit payload lengths (`uint64_t`) and up to 65,535 bytes of metadata (`uint16_t`). `EnvelopeView::from()` / `MessageView::from()` and `EnvelopeEncoder` do not impose an artificial frame-size ceiling—size limits are enforced at the **transport and allocator boundaries** that actually own fixed buffers (for example, `UdpInputChannel` enforces `MaxDatagramBytes = 65535`, TCP framing enforces `ingress.max_frame_size`, and pool-backed channels bound reads to their `BufferPool` block size).

`EnvelopeView::from()` / `MessageView::from()` accepts only complete frames whose declared header, metadata, and payload lengths exactly consume the provided byte span. Length arithmetic and wire-field conversions are overflow-checked before reading or writing a frame. Packing via `EnvelopeEncoder::packInto()` / `EnvelopeEncoder::pack()` that cannot be represented by the wire format (such as metadata exceeding `uint16_t::max()`) reports failure by returning zero or `std::nullopt`.

Datagram pollers use receive flags that expose truncation. A truncated datagram is returned as `std::errc::message_size` and is not parsed or dispatched as a complete frame. Batched pollers mark individual truncated slots and preserve that information through channel wrappers. File, in-process, simulation, and mock input paths reject oversized input rather than silently accepting a prefix.

For file-backed shared memory, a mapping is accepted only when its backing file and validated header/capacity match the configured layout. Invalid mappings are rejected rather than resized or reinitialized. Slots with invalid lengths are rejected instead of copied as truncated messages.

## 7. Versioning, Protocol Evolution & Full-Chain Compatibility

Wire formats and message headers adhere strictly to Semantic Versioning (`MAJOR.MINOR.PATCH`) to allow heterogeneous deployments across distributed pipelines:

### 1. Wire Framing Versioning
- **`EnvelopeHeader::version`**: Byte 2 of the 22-byte header defines the wire framing format version (currently `1`).
- **Major Bumps (`X.0.0`)**: Triggered by changes to byte alignments, structural field removals/renames, or redefinition of header field units (e.g. modifying `timestampNs` domain). Handlers reading incompatible major versions discard or dead-letter frames with explicit error codes rather than parsing corrupted offsets.
- **Minor Additions (`0.Y.0`)**: Handled via extensible metadata sections or Tag-Length-Value (TLV) extension blocks. New protocol IDs registered in `MetadataCatalog` are backward-compatible.

### 2. Full-Chain Compatibility & The Transit Problem
In multi-stage pipelines ($\text{Producer } v2 \to \text{Handler } v1 \to \text{Consumer } v2$):
- **Unknown Extensions Preservation**: Intermediate handlers on older versions ($v1$) that deserialize frames must preserve unparsed metadata extension bytes in `MessageView` and re-attach them intact upon re-serialization, preventing downstream $v2$ consumers from losing critical routing or tracing metadata.
- **Zero-Copy Pass-Through**: Routing, filtering, and inspection handlers (`RouteHandler`, `SplitHandler`, `ScatterHandler`) forward original byte spans (`IngressFrame` / `MessageView`) directly without deserialization/re-serialization cycles, guaranteeing byte-exact preservation across version hops.
- **Tolerant Reader**: All deserializers ignore unrecognized trailing metadata or payload fields, and apply sensible fallback defaults when encountering older frames missing newly introduced optional fields.
- **Detailed Reference**: See [docs/features/message/021-message-versioning-wire-evolution-and-chain-compatibility.md](../features/message/021-message-versioning-wire-evolution-and-chain-compatibility.md).

