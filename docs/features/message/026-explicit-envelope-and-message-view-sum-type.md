# 026: Explicit `EnvelopeView` and `MessageView` Sum Type

## Overview & Problem Statement

Previously, `Backend::MessageView` was a flat ~72-byte struct storing `m_rawBuffer`, `m_metadata`, `m_payload`, `m_timestampNs`, `m_protocol`, `m_lease`, and `m_version`. Distinguishing a validated wire envelope from a bare or rebound payload relied on runtime heuristics (`hasWireEnvelope()` checking `m_rawBuffer.size() >= ... && m_rawBuffer.data() != m_payload.data()`) and `RawProtocol` sentinel checks.

Inspired by the Rust `proxy-core` `EnvelopeView` + `MessageView` (`Enveloped(EnvelopeView) | Raw(&[u8])`) design, this refactor introduces a dedicated `Backend::EnvelopeView` type and backs `Backend::MessageView` with an explicit sum type (`Common::Types::Variant<EnvelopeView, RawMessageView>`).

---

## Architecture & How It Works

```mermaid
flowchart TD
    Bytes["Raw Wire Buffer (span&lt;const byte&gt;)"] -->|"EnvelopeView::from()"| Env["EnvelopeView (24B, validated by construction)"]
    Payload["Bare / Rebound Payload"] --> Raw["RawMessageView (payload, metadata, ts, protocol, version)"]
    Env --> MV["MessageView = Variant&lt;EnvelopeView, RawMessageView&gt; + ObserverPtr&lt;Lease&gt;"]
    Raw --> MV
    MV -->|"isEnveloped() == true"| FastSend["IOutputChannel::send(env.frame()) (zero-copy wire forward)"]
    MV -->|"isEnveloped() == false"| PackSend["IOutputChannel::send() packs EnvelopeHeader + payload"]
```

1. **`EnvelopeView` (`backend/interface/include/backend/message/EnvelopeView.hpp`, `backend/interface/src/message/EnvelopeView.cpp`)**:
   - Guaranteed valid by construction via `EnvelopeView::from(span<const std::byte> buffer)`.
   - Compact 24-byte layout (`m_frameData`, `m_timestampNs`, `m_payloadLength`, `m_metadataLength`, `m_protocol`, `m_version`) that slices `frame()`, `metadata()`, and `payload()` on demand.
   - Exposes `getMetadata<T>()` for safe, unaligned-cast-free metadata deserialization.
2. **Sum-Type `MessageView` (`backend/interface/include/backend/message/MessageView.hpp`, `backend/interface/src/message/MessageView.cpp`)**:
   - Stores `Common::Types::Variant<EnvelopeView, RawMessageView>` alongside `Common::Memory::ObserverPtr<Lease> m_lease`.
   - `isEnveloped()` checks `m_view.is<EnvelopeView>()` directly, replacing `hasWireEnvelope()`.
   - `asEnvelope()` returns `std::optional<EnvelopeView>` and `view()` exposes the underlying `VariantType` for `match(...)`.
   - `withPayload(newPayload)` returns a `RawMessageView`-backed `MessageView` preserving `protocol`, `metadata`, `timestampNs`, `version`, and `m_lease`.
3. **Call-Site Updates**:
   - Updated `backend/interface/src/channel/IOutputChannel.cpp`, `test/TestUdpIngress.cpp`, and `test/TestChannels.cpp` from `hasWireEnvelope()` to `isEnveloped()`.

---

## Design Decisions

- **Separate `EnvelopeView` file pair**: Placed `EnvelopeView` in `backend/interface/include/backend/message/EnvelopeView.hpp` and `backend/interface/src/message/EnvelopeView.cpp` per the single-class-per-file policy.
- **Compact 24-byte `EnvelopeView`**: Storing the base pointer + lengths instead of three `span`s keeps `EnvelopeView` at 24 bytes and `MessageView` at 64 bytes (down from 72 bytes).
- **Retain `ObserverPtr<Lease> m_lease` on `MessageView`**: `VendorOutputChannel::send(const MessageView&)` needs O(1) access to the originating `VendorRelayNode` without manual pointer-keyed registries or thread-local state.

---

## Concrete Examples

### Parsing and Inspecting an Envelope

```cpp
if (auto env = Backend::EnvelopeView::from(wireBytes)) {
    auto frame = env->frame();
    auto payload = env->payload();
    auto meta = env->getMetadata<Backend::Net::UdpMetadata>();
}
```

### Pattern Matching `MessageView`

```cpp
message.view().match(
    [](const Backend::EnvelopeView& env) {
        // Complete validated wire frame available via env.frame()
    },
    [](const Backend::RawMessageView& raw) {
        // Bare or rebound payload; pack envelope before wire egress
    });
```

---

## Tasks / Checklist

- [x] Implement `Backend::EnvelopeView` in `backend/interface/include/backend/message/EnvelopeView.hpp` and `backend/interface/src/message/EnvelopeView.cpp`.
- [x] Refactor `Backend::MessageView` to wrap `Common::Types::Variant<EnvelopeView, RawMessageView>`.
- [x] Replace `hasWireEnvelope()` with `isEnveloped()` across `IOutputChannel.cpp`, `TestUdpIngress.cpp`, and `TestChannels.cpp`.
- [x] Format all modified files with `clang-format` and verify all 151 C++ tests pass.
