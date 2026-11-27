# Issue: Remaining Large-Payload Enhancements (Tiered Pools & Configurable SHM Slots)

**Status:** Open (Follow-up to `docs/features/message/027-shm-out-of-band-slab-and-ingress-headroom.md` and `docs/features/message/028-stage-and-reference-file-pipeline.md`)  
**Related Backlog Entry:** `docs/issues/RUNNING_ISSUES.md` (§2.1)

---

## Completed
- `BufferPool::DefaultBlockSize` increased to `65664` bytes with `UdpInputChannel` preamble headroom (`027`).
- Out-of-band lock-free `ShmSlabAllocator` (`Version = 4`, up to `65664` bytes) implemented in C++ (`backend/shm`) and Rust (`crates/proxy-shm`) (`027`).
- `MappedFileFrameBacking` in `IngressFrame` with SHM-internal `ShmSlot::FlagStagedFile` staging, `file_ingress_handler`, `file_egress_handler`, and `XmlVerificationHandler` zero-copy support implemented (`028`).

---

## Remaining Work

### 1. Size-Tiered `BufferPool` *(Phase 1 follow-up)*
- **Problem:** Every `BufferPool` still pre-allocates `4096 × 65664 B` (`~256 MB`), which wastes RAM when most traffic consists of small MTU packets on stream/file channels.
- **Proposed Solution:** Split `BufferPool` into a hot **2 KB** tier for normal MTU traffic and a smaller **~66 KB** tier for jumbo frames, with automatic fallback from small → large if the small tier is exhausted.

### 2. Configurable `shm.slot_size` per SHM Channel *(Phase 2 follow-up)*
- **Problem:** `ShmSlot` hardcodes `1976`-byte inline payloads. Pipelines whose *standard* load is 4 KB–64 KB payloads currently pay two lock-free CAS operations per message (ring + slab).
- **Proposed Solution:** Use `ShmHeader::slotPayloadSize` with dynamic slot-stride indexing configurable per channel (e.g., `shm.slot_size` in `chains/*.toml`), and expose `shm.slab_capacity` for tuning overflow slab blocks.
