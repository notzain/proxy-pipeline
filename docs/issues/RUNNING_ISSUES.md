# Running Issues & Tactical Workarounds Log

This document tracks active issues, friction points, design tensions, and temporary tactical workarounds ("hacks") implemented during development. It serves as a backlog of technical debt and architectural improvements to replace with permanent solutions.

---

## Active Issues & Workarounds

### 1. Studio Binary & Preset Resolution (Current Hack)
- **Problem**: `proxyctl run` strictly requires `--preset` (`-p`) or `--bin-dir` (`-B`). However, the Studio Web UI (Portal landing page at `/` and Builder at `/builder/`) had no mechanism for the user to choose a build preset, nor did `proxyctl studio` forward preset/bin-dir arguments to the underlying `frontend_runner.py` and child `proxyctl run` invocations.
- **Current Tactical Workaround (Hack)**:
  - Force `proxyctl studio` CLI to require/accept `--bin-dir` (`-B`) and `--preset` (`-p`).
  - Pass the resolved binary directory or preset directly into `frontend_runner.py` as default execution context.
  - In `frontend_runner.py`, pass `--bin-dir` / `--preset` down when spawning `proxyctl run` processes.
- **Long-Term Target Architecture**:
  - **Version-Driven Auto-Resolution**: When handlers support version keys in chain configurations (see `012-handler-definition-discovery-and-versioning-across-decoupled-repositories.md`), `proxyctl` should automatically locate and run the appropriate handler binary from the Conan 2 package cache or local builds based on the requested version without requiring manual bin-dir pathing.
  - **Studio UI File/Preset Picker**: Add a dynamic build preset / binary directory selector or file picker directly in the Web UI control deck so users can switch between build targets on the fly.

---

### 2. Schema Discovery in Decoupled / Monorepo Transitions
- **Problem**: `proxyctl validate` must check configuration options against handler schemas without requiring binaries to be compiled. Currently, it scans `handler/*/handler.schema.json` via local monorepo path assumptions.
- **Current State**: Works well in-tree, but fails if `proxyctl` is extracted to an independent repository or if third-party handlers are imported.
- **Long-Term Target Architecture**:
  - Implement Tier 3 discovery: querying Conan 2 package metadata (`conan cache path <handler>/<version>`) to read `res/handler.schema.json`.

---

### 3. Trace Assertions Backend Requirement
- **Problem**: When running trace assertions (`--assert-trace`), chains originally configured with `backend = "shm"` or `backend = "socket"` failed trace diffs because live transports produce different timing, thread IDs, and memory addresses compared to the deterministic simulator.
- **Current Tactical Workaround**:
  - `proxyctl run` automatically forces the backend override to `"sim"` when `--pcap`, `--assert-trace`, or `--export-trace` flags are present (unless explicitly overridden).
- **Long-Term Target Architecture**:
  - Formalize trace capability contracts per backend: declare whether a backend supports deterministic replay vs. live telemetry-only capture.

---

### 4. Studio Control Deck Chain Visualization
- **Problem**: In the Studio Portal landing page (`/`), selecting a chain only shows the file name, handler count, and default backend in a dropdown. The operator has no quick visual feedback on the chain's topology, channel wiring, or execution stages before clicking "Start Chain".
- **Desired Feature / Enhancement**:
  - Provide a **condensed / compact visual representation of the selected chain** right in the Control Deck (e.g. an inline mini-DAG, flow pills `[Ingress] ➔ (in_ch) ➔ [Filter] ➔ (out_ch) ➔ [Egress]`, or a collapsed collapsible topology preview).
  - This allows developers to instantly verify channel connections, fan-outs, and handler sequences without having to switch tabs to the Visual Builder.

---

### 5. Studio Control Deck Ingress PCAP Capture Visibility
- **Problem**: In the Studio Portal Control Deck (`/`), the "Ingress PCAP Capture (Optional)" dropdown is currently visible across all transport backends (`file`, `socket`, `shm`, `uds`, `sim`), even though PCAP replay is strictly a capability of the simulation (`sim`) backend.
- **Desired Feature / Enhancement**:
  - Dynamically display the **"Ingress PCAP Capture"** control only when the selected backend is `"sim"` (e.g., using `v-if="selectedBackend === 'sim'"`).
  - Hide or disable it for live transport backends (`socket`, `file`, `shm`, `uds`) where PCAP packet injection is not supported, preventing operator confusion.
