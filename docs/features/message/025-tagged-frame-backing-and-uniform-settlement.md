# 025: Tagged `FrameBacking` in `IngressFrame` and Uniform Frame Settlement

## Overview & Problem Statement

Previously, `Backend::IngressFrame` stored a `span<const std::byte>` alongside a `mutable Lease` (`void* m_context` + `SettlerFn` + `DeleterFn`) for every transport. Even `StagedPoolWindow`—which manages blocks from `Common::Memory::BufferPool`—had to wrap each `BufferPool::BlockLease` in a type-erased `Lease` and settle it through an indirect function-pointer call (`StagedPoolWindow::settleBlock`).

Meanwhile, `Core::Threading::Detail::dispatchFrames` in `core/src/threading/MessageDispatcher.cpp` extracted `Lease`s into a `ParallelArray<128, Backend::MessageView, Backend::Lease>` and passed them to `Core::Handler::IHandler::processBatch()`, coupling the dispatcher to `Lease` extraction even when frames were pool-backed.

Inspired by the Rust `proxy-core` `FrameBacking` enum and `Handler::process_frames()` design, this refactor introduces a tagged `FrameBacking` variant inside `IngressFrame` and moves frame settlement into `IHandler::processFrames()`.

---

## Architecture & How It Works

```mermaid
flowchart LR
    subgraph Ingress["Input Channels"]
        Pool["StagedPoolWindow (Socket/UDS/File/TCP/UDP/InProc/Sim/Mock)"]
        Ext["External Zero-Copy (SHM / Vendor)"]
    end

    subgraph Frame["IngressFrame (64-byte cache line)"]
        FB["FrameBacking = Variant&lt;monostate, PooledFrameBacking, LeasedFrameBacking&gt;"]
    end

    subgraph Dispatch["MessageDispatcher + IHandler"]
        Resolve["frame.resolveMessageView() (attaches Lease if LeasedFrameBacking)"]
        Process["IHandler::processFrames(frames, validIndices, messages)"]
        Settle["frames[idx].settle(Ack | Reject)"]
    end

    Pool -->|"assign(bytes, pool, idx)"| FB
    Ext -->|"assign(bytes, lease)"| FB
    FB --> Resolve --> Process --> Settle
```

1. **Tagged `FrameBacking` (`backend/interface/include/backend/message/IngressFrame.hpp`)**:
   - `std::monostate`: Empty frame.
   - `PooledFrameBacking`: Move-only RAII struct holding `{ payload, BufferPool*, blockIndex }` that calls `pool->release(blockIndex)` directly on destruction, move-assignment, `reset()`, or `settle()`.
   - `LeasedFrameBacking`: Holds `{ payload, Lease }` for externally pinned memory (`ShmSlotLease`, `VendorRelayNode`, etc.).
   - `sizeof(IngressFrame) == 64` is preserved via `static_assert`.
2. **Backing-Agnostic `IngressFrame` API**:
   - Overloaded `assign(...)` for both `Lease` and `BufferPool&` + `blockIndex`.
   - Uniform `isActive()`, `settle(Settlement)`, `ack()`, `reject()`, `reset()`, and `resolveMessageView()` (which attaches `LeasedFrameBacking::lease` to the returned `MessageView` when present).
3. **`StagedPoolWindow` (`backend/interface/include/backend/memory/StagedPoolWindow.hpp`)**:
   - `StagedSlot` stores `{ writable, BufferPool*, blockIndex }` directly with no `Lease` construction.
   - `assignFrame(idx, frame, byteLength, format)` transfers ownership of the staged block into `PooledFrameBacking`.
4. **Uniform Dispatch & Settlement (`core/src/threading/MessageDispatcher.cpp`, `core/src/handler/IHandler.cpp`)**:
   - `dispatchFrames()` builds `SmallSpanBuffer<MessageView, 128>` and `SmallSpanBuffer<std::size_t, 128>` without touching `Lease` or `ParallelArray`.
   - `IHandler::processFrames()` invokes `onBatchReceived()`, handles simulation tracing and DLQ diversion, and settles `frames[validIndices[k]]` uniformly with `Settlement::Ack` or `Settlement::Reject`.

---

## Design Decisions

- **Keep `IngressFrame` public API backing-agnostic**: Avoided `assignPooled()`, `isPooled()`, `hasLease()`, or `takeLease()` methods on `IngressFrame` so callers interact uniformly via `assign()`, `isActive()`, `settle()`, and `resolveMessageView()`. Callers that explicitly need the underlying variant (e.g. `TestVendorBackend.cpp`) inspect `frame.backing()`.
- **Attach external `Lease` inside `IngressFrame::resolveMessageView()`**: Eliminates `LeasedFrameBacking` inspection inside `MessageDispatcher.cpp` while preserving `VendorOutputChannel` consuming-forward support via `MessageView::token()`.
- **Preserve `mutable FrameBacking m_backing`**: `Common::Queue::SpscQueue::drainContiguous()` passes `span<const IngressFrame>` to consumers, so `settle()` / `ack()` / `reject()` remain `const`-callable on drained frames.
- **No `Lease` on the pooled path**: Returning a `BufferPool` block no longer incurs an indirect `SettlerFn` call or pointer chase through `BufferPool::BlockLease`.

---

## Concrete Examples

### Populating an `IngressFrame` from `StagedPoolWindow`

```cpp
// Previously: frames[i].assign(dest.subspan(0, totalBytes), std::move(m_poolWindow[i].lease), PayloadFormat::Enveloped);
m_poolWindow.assignFrame(i, frames[i], totalBytes, ::Backend::PayloadFormat::Enveloped);
```

### Dispatching and Settling Uniformly

```cpp
// core/src/threading/MessageDispatcher.cpp
for (std::size_t i = 0; i < frames.size(); ++i) {
    auto optView = frames[i].resolveMessageView();
    if (!optView) {
        frames[i].reject();
        recordMalformedEnvelope(channelName, frames[i].size(), invalidEnvelopeCount, droppedCounter);
        continue;
    }
    views[validCount] = *optView;
    validIndices[validCount] = i;
    ++validCount;
    batchBytes += frames[i].size();
}
handler.processFrames(channelName, frames, indicesSpan, messagesSpan);
```

---

## Tasks / Checklist

- [x] Replace `IngressFrame` raw `m_payload` + `m_lease` fields with `FrameBacking` (`std::monostate`, `PooledFrameBacking`, `LeasedFrameBacking`) while preserving `sizeof(IngressFrame) == 64`.
- [x] Update `StagedPoolWindow` to store `{ writable, BufferPool*, blockIndex }` and transfer blocks via `assignFrame()`.
- [x] Update all 7 `StagedPoolWindow` consumers (`PooledSocketReceive`, `FileInputChannel`, `InProcInputChannel`, `SimInputChannel`, `TcpInputChannel`, `UdpInputChannel`, `MockInputChannel`).
- [x] Attach `Lease` inside `IngressFrame::resolveMessageView()` and add `IHandler::processFrames()` for uniform frame settlement.
- [x] Remove `ParallelArray<128, MessageView, Lease>` and `Lease` handling from `MessageDispatcher.cpp`.
- [x] Update `TestShmBackend.cpp` and `TestVendorBackend.cpp` and verify all 151 C++ tests pass.
