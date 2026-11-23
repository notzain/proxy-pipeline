---
name: proxy-running-chains
description: >-
  Use this skill when running, validating, or debugging multi-handler chains
  using proxyctl, chains/*.toml, or scripts/chain_runner.py.
---

# Running & Validating Handler Chains

## 1. Unified CLI (`proxyctl`)
Use `tools/proxyctl` for validating, running, inspecting, and launching the Web Studio:
- `proxyctl validate <chain.toml>` — validates handler configs against `handler.schema.json`.
- `proxyctl run <chain.toml> --preset <preset>` (or `--bin-dir <dir>`) — launches the handler chain.
- `proxyctl run <chain.toml> --assert-trace ...` — runs deterministic simulation trace assertions (uses `sim` backend contract).
- `proxyctl studio --preset <preset>` (or `--bin-dir <dir>`) — starts the Web Studio UI.

## 2. Declarative Chain Configs (`chains/*.toml` or `.json`)
- `backend`: Shared transport backend (`"file"`, `"socket"`, `"shm"`, `"uds"`, `"sim"`, etc.).
- `config`: Global / backend transport parameters (e.g., channel paths, UDP hosts/ports).
- `handlers`: List of handler instances declaring `type`, unique `name`, channel bindings (`input_channel`, `output_channel`), and handler-specific `config`.

## 3. Standalone Chain Runner (`scripts/chain_runner.py`)
For direct headless process supervision:
```bash
./scripts/chain_runner.py chains/example_file_chain.toml
./scripts/chain_runner.py chains/example_socket_chain.toml --bin-dir ./build/gcc16-debug/bin
```
Coordinates `SIGINT` / Ctrl+C across all child processes for graceful shutdown.
