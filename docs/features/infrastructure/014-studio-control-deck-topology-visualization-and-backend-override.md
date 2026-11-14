# Feature 014: Studio Control Deck Topology Visualization and Backend Override Decoupling

## Overview & Problem Statement
In the Studio Portal landing page (`/`), operators configure and launch pipeline chains. However, previously:
1. **Lack of Instant Structural Insight**: Selecting a chain only displayed its file name, total handler count, and default backend in a dropdown. Operators lacked immediate visual feedback on the pipeline's execution topology, handler stages, and channel interconnects before clicking **Start Chain**.
2. **Backend Selector Coupling Bug**: The "Transport Backend" dropdown had an event handler bound to `onChainSelected()`. Changing the transport backend unintentionally triggered `onChainSelected()`, which re-queried the chain configuration file and snapped `selectedBackend` back to the default backend declared in that file. This made it impossible to override the transport backend from the Control Deck.
3. **Ingress PCAP Dropdown Clutter**: The PCAP capture dropdown was visible for all transport backends (`file`, `socket`, `shm`, `uds`), even though PCAP replay is strictly a capability of the simulation (`sim`) backend.

## Architecture & How It Works

### 1. Chain Topology Projection in API (`/api/runner/chains`)
When `list_chains()` queries the available `.toml` and `.json` chain configuration files in `chains/`, it invokes `project_chain_topology(cfg, f.stem)`:
- Normalizes input/output channels across legacy and current schema standards.
- Discovers nodes, roles, protocols, and directed channel edges.
- Packages `{ "nodes": [...], "edges": [...] }` directly into each chain descriptor in the API response.

### 2. Compact Staged Flow Strip in Control Deck
The Control Deck renders a compact topology preview card below the form inputs:
- Groups handlers into sequential execution stages computed via topological depth traversal from ingress roots.
- Handles splits, fan-outs, and merges naturally by rendering parallel handlers in a vertical column for that stage.
- Simplifies connectors to clean directional transition arrows (`➔`) without channel name labels, avoiding clutter and ambiguity across multi-branch edges.

```mermaid
flowchart LR
    subgraph Stage0["Ingress Stage"]
        A["[DUMMY_SEND] sender_1"]
    end
    subgraph Stage1["Split Stage"]
        B["[SPLIT_HANDLER] splitter_1"]
    end
    subgraph Stage2["Parallel Branch Sinks"]
        C["[DUMMY_RECEIVE] receiver_1"]
        D["[PRINT_HANDLER] printer_1"]
    end
    Stage0 --> Stage1 --> Stage2
```

### 3. Decoupled Backend Selection & PCAP Visibility
- `selectedBackend` is now updated via `onBackendChanged()`, syncing session context without re-loading the chain's default backend.
- Fixed layout jittering by locking the Control Deck form grid to 3 stable columns (`repeat(3, minmax(0, 1fr))`) and using CSS visibility/opacity toggling (`.pcap-hidden`) so showing or hiding the PCAP dropdown does not re-flow or resize the other dropdowns.
- Created dedicated root directory `pcaps/` for PCAP captures and moved `sample_orders.pcap` into it. `list_pcaps()` now cleanly scans only `pcaps/` so users can simply drag and drop `.pcap` files there.

## Tasks / Checklist
- [x] Enhance `list_chains()` in `tools/studio/frontend_runner.py` to import `project_chain_topology` and project/return topology nodes and edges.
- [x] Add reactive getters `activeChainInfo` and `activeTopology` in `tools/studio/portal/js/portal.js`.
- [x] Separate `onBackendChanged()` from `onChainSelected()` to enable transport backend overrides.
- [x] Render compact flow pills and connectors in `tools/studio/portal/index.html` using `<span class="chain-flow-step">` (petite-vue compatible).
- [x] Restrict PCAP capture dropdown visibility without grid layout jumps via `.form-group-pcap.pcap-hidden` and fixed 3-column layout.
- [x] Establish dedicated `pcaps/` root directory and update `list_pcaps()` to scan `pcaps/*.pcap`.
- [x] Add CSS styling for `.chain-preview-card`, `.chain-node-pill`, `.node-type-tag`, and `.chain-flow-connector` in `tools/studio/portal/css/portal.css`.
- [x] Update unit test in `test/test_frontend_runner.py` to assert topology payload structure.
- [x] Update `docs/issues/RUNNING_ISSUES.md`.
