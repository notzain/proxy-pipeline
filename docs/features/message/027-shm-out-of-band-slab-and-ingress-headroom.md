# 027: SHM Out-of-Band Large-Payload Slab & Ingress Buffer Headroom

## 1. Overview & Problem Statement

### Why It's Needed
Proxy's shared-memory transport (`backend-shm`) uses fixed `2048`-byte `ShmSlot`s so small network packets stay cache-local and fast (`<= 1976` bytes of payload). However, this created two practical limits:

1. **1,976-Byte Hard Cap on SHM:** Any message larger than `1976` bytes (such as 4 KB–10 KB XML orders, large JSON payloads, or jumbo datagrams) was immediately rejected by `ShmOutputChannel::sendWithStatus()` with `ChannelSendStatus::FatalError` and dropped.
2. **Ingress Preamble Truncation on Max-Size UDP:** `BufferPool::DefaultBlockSize` was `65536` bytes, and `UdpInputChannel::receiveBatch()` capped each receive buffer at `MaxEnvelopeFrameBytes` (`65535`) *including* the 66-byte `EnvelopeHeader` + `UdpMetadata` preamble—leaving only `65469` bytes for the UDP payload and causing legal max-size IPv4 UDP datagrams (up to `65507` bytes) to be truncated (`MSG_TRUNC`) and dropped.

---

## 2. Architecture & How It Works

### Two-Tier SHM Storage (`ShmRingBuffer` + `ShmSlabAllocator`)
Both `ShmRingBuffer` (C++) and `proxy_shm::ShmRingBuffer` (Rust) now use `ShmHeader` **Version 4** over a single memory-mapped file laid out contiguously:

```
[ ShmHeader | ShmSlot[capacity] | slab next-links[slabCapacity] | slab blocks[slabCapacity] ]
```

* **`<= 1976` bytes (`FlagInline`):** Copied directly into `ShmSlot::payload` with zero extra atomic operations.
* **`1977 .. 65664` bytes (`FlagIndirect`):** Written into an out-of-band block acquired from `ShmSlabAllocator` (a lock-free, index-based Treiber free-list with a 32-bit ABA tag in `ShmHeader::slabHead`). Only the 4-byte `slabIndex` is stored in `ShmSlot::payload`.
* **Zero-Copy Lease Reclamation:** `ShmRingBuffer::popFrame()` points `IngressFrame` directly at the inline slot or the slab block. When the handler settles the frame (`ack()`, `reject()`, or destruction), `ShmSlotLease::settle()` returns `slabIndex` to `ShmSlabAllocator` before advancing `ShmSlot::sequence`.

```mermaid
flowchart LR
    P["Producer push(msg)"] -->|"<= 1976 B"| IN["Inline: memcpy to ShmSlot.payload<br/>flags = FlagInline"]
    P -->|"> 1976 B"| ACQ["ShmSlabAllocator::acquire()<br/>(lock-free CAS on slabHead)"]
    ACQ -->|"slabIndex"| SLAB["memcpy to slab block<br/>ShmSlot.payload = slabIndex, flags = FlagIndirect"]
    IN --> POP["Consumer popFrame() -> IngressFrame"]
    SLAB --> POP
    POP -->|"ack() / reject()"| SET["ShmSlotLease::settle()"]
    SET -->|"if FlagIndirect"| REL["ShmSlabAllocator::release(slabIndex)"]
    REL --> SLOTREL["Release ShmSlot::sequence"]
```

### Ingress Preamble Headroom
* `Common::Memory::BufferPool::DefaultBlockSize` (`common/include/common/memory/BufferPool.hpp`) is increased to `65664` bytes (`64 KB + 128 B` cache-aligned headroom).
* `UdpInputChannel::receiveBatch()` (`core/src/net/UdpInputChannel.cpp`) sizes each receive span to `min(dest.size(), MaxEnvelopeFrameBytes + EnvelopePreambleSize)`, allowing full 65,507-byte IPv4 UDP datagrams alongside the 66-byte preamble.

---

## 3. Design Decisions & Trade-offs

* **Why not make `ShmSlot` 64 KB?** At `4096` slots, 64 KB slots would consume `256 MB` per channel and cause cache misses on normal MTU packets. Keeping `ShmSlot` at `2048` bytes preserves the single-CAS, sequential-access fast path for small packets while supporting up to `65664` bytes via the 64-block overflow slab (~`4.2 MB` per channel).
* **Single `mmap` file instead of a second slab file:** Embedding the slab in the same file avoids extra file descriptors, path configuration, and cross-process cleanup. `ShmRingBuffer` owns the `mmap` and `ShmSlabAllocator` borrows non-owning pointers into it.
* **Index-based free-list (`uint32_t`) instead of pointers:** Because `mmap` can map the backing file at different virtual addresses in separate processes, `ShmSlabAllocator` links free blocks by array index rather than raw pointer.

---

## 4. Concrete Examples

* **Verification test:** `test/TestShmBackend.cpp` (`[shm][large-payload]`) exercises 4 KB (`4096`), 10 KB (`10240`), and 64 KB (`65535`) payloads plus an 80-message recycling loop exceeding `DefaultSlabCapacity` (`64`).
* **Release benchmark (`100,000` messages, `udp_ingress_handler_shm` → `perf_sink_handler_shm`):**
  * **512 B Inline:** `161,877.1 msg/s` (`79.04 MB/s`)
  * **4,096 B Indirect:** `162,086.5 msg/s` (`633.15 MB/s`, `219.28 µs` avg latency)

---

## 5. Checklist
- [x] Increase `BufferPool::DefaultBlockSize` to `65664` bytes and update `UdpInputChannel::receiveBatch()` headroom.
- [x] Extract `ShmSlabAllocator` (`backend/shm/include/backend/shm/ShmSlabAllocator.hpp`, `backend/shm/src/ShmSlabAllocator.cpp`) and `ShmRegionLayout` in `backend/shm/src/ShmRingBuffer.cpp`.
- [x] Update `ShmHeader` (Version 4), `ShmSlot`, `ShmSlotLease`, and `ShmOutputChannel`.
- [x] Add Rust parity in `crates/proxy-shm/src/ring_buffer.rs` for `perf_sink_handler_shm`.
- [x] Add failing-first unit tests in `test/TestShmBackend.cpp` and verify all `[shm],[net][udp]` tests pass.
