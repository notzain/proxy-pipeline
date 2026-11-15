# Feature 015: Zero-Dependency Channel Wiretap & Studio Payload Inspection

- **ID**: `015-channel-wiretap-inspection-and-zero-dependency-transports`
- **Subsystem**: `infrastructure`
- **Related Docs**:
  - `docs/features/infrastructure/013-unified-developer-and-operations-cli-proxyctl.md`
  - `docs/features/infrastructure/014-studio-control-deck-topology-visualization-and-backend-override.md`
  - `docs/architecture/control-plane-simulation-and-telemetry.md`
  - `docs/issues/RUNNING_ISSUES.md`

---

## 1. Overview & Problem Statement

Prior to this work, operators observing running Proxy pipelines in the Web Studio (`/telemetry/` or `/dashboard/`) could only observe aggregate counters (ingress rates, drop counts, p99 latencies). There was no mechanism to **wiretap a channel edge** to inspect live payloads, EnvelopeHeaders, or raw byte streams in real time.

Furthermore, transport mechanisms exhibit fundamentally different physics that introduce severe risks when snooping:
1. **Shared Memory (`shm`)**: Fast and naturally non-destructive if read at `writeIndex` without advancing `readIndex`.
2. **Filesystem (`file`)**: Naturally non-destructive by observing directory files.
3. **UDP Datagrams (`socket`)**: Direct socket re-binding on the same port with `SO_REUSEPORT` causes the OS kernel to round-robin/steal datagrams from legitimate downstream consumers.
4. **UNIX Domain Sockets (`uds`)**: Strict point-to-point sockets reject duplicate listeners (`EADDRINUSE`).

Under the strict constraint of **introducing no external dependencies**, this feature establishes a safe, non-destructive wiretap architecture for supported transports while gracefully omitting network sockets and documenting the prerequisites required to tap them in future phases.

---

## 2. Architecture & How It Works

```mermaid
flowchart TD
    subgraph UI ["Studio Telemetry Dashboard (/telemetry/)"]
        Click["Click Channel Edge / Label"] --> Drawer["Open Wiretap Panel Drawer"]
        Drawer --> SSE["EventSource: /api/channels/{channel_id}/stream?rate=5"]
        Drawer --> Snap["Fetch: /api/channels/{channel_id}/snapshot"]
        Drawer --> Tabs["Tabs: Envelope Header | Formatted JSON/XML | Hexdump"]
    end

    subgraph Server ["Studio Backend (tools/studio/frontend_runner.py)"]
        SSEHandler["SSE Endpoint /api/channels/{channel}/stream"]
        SnapshotHandler["Snapshot Endpoint /api/channels/{channel}/snapshot"]
        Router["Backend Transport Dispatcher"]
        
        SSEHandler --> Router
        SnapshotHandler --> Router
    end

    subgraph Engine ["Zero-Dependency Wiretap (tools/proxy_runner/wiretap.py)"]
        Router -->|shm| ShmTap["ShmWiretap<br/>(mmap.ACCESS_READ at writeIndex)"]
        Router -->|file| FileTap["FileWiretap<br/>(Directory polling)"]
        Router -->|sim| SimTap["SimWiretap<br/>(Coordinator hold socket)"]
        Router -->|socket / uds| OmitNotice["Informational Notice:<br/>Omitted to prevent packet theft"]
    end
```

### Transport Wiretap Semantics:
- **`shm` (Shared Memory)**:
  - Opens `/tmp/proxy_shm_{channel}.dat` with `mmap.ACCESS_READ`.
  - Reads committed ring buffer slots up to `writeIndex` without modifying `readIndex` (at offset 72).
  - Handles ring buffer wrapping and capacity boundaries cleanly. Downstream consumers experience zero contention or message loss.
- **`file`**:
  - Watches `/tmp/proxy_file_{channel}` for newly written messages and decodes them non-destructively.
- **`socket` & `uds` (Omitted in Zero-Dependency Mode)**:
  - Direct socket re-binding is blocked to prevent message loss.
  - Returns clear diagnostics explaining why the backend is omitted and points operators to safe alternatives.

---

## 3. Web Studio Wiretap UI Integration

1. **Interactive SVG Edges**:
   - In `/telemetry/`, channel connectors (`path.topology-edge`) and labels (`text.topology-edge-label`) feature pointer hover states and glow highlights.
   - Clicking an edge opens the **Channel Wiretap Drawer**.
2. **Wiretap Drawer Controls**:
   - Live streaming via Server-Sent Events (SSE).
   - Rate selector: 1 Hz (Slow), 5 Hz (Normal), 10 Hz (Fast) to ensure the browser DOM is never overwhelmed by high-throughput pipelines.
   - **Pause / Resume** and **Clear Buffer** buttons.
3. **Payload Inspection Views**:
   - **Envelope Header Tab**: Shows magic (`0x5058`), version, protocol, timestamp (ns and ISO), metadata length, and payload size.
   - **Formatted Payload Tab**: Displays pretty-printed JSON (if valid) or formatted raw text.
   - **Hexdump Tab**: Traditional 16-byte offset hex + ASCII view.

---

## 4. Future Roadmap for Network Backends (`socket` & `uds`)

To enable safe tapping of `socket` and `uds` in subsequent phases without risking packet theft:
1. **Transport-Level Mirror Tap**:
   - Add an optional secondary destination configuration in C++ `SocketOutputChannel` and `UdsOutputChannel` (`channel.<name>.mirror_port` or `/tmp/proxy_uds_<ch>_tap.sock`).
   - Packets are copied to the mirror non-blockingly only when a wiretap client is attached.
2. **Passive BPF / libpcap Packet Sniffing**:
   - Sniff loopback interface UDP traffic via BPF filters (`udp port <port>`) without binding application sockets.

---

## 5. Tasks / Checklist
- [x] Create modular zero-dependency wiretap engine in `tools/proxy_runner/wiretap.py`.
- [x] Implement non-destructive `ShmWiretap` using `mmap.ACCESS_READ`.
- [x] Implement `FileWiretap` watching channel directories.
- [x] Expose `/api/channels/{channel}/stream` (SSE) and `/api/channels/{channel}/snapshot` in `tools/studio/frontend_runner.py`.
- [x] Make SVG topology edges in `tools/studio/telemetry_dashboard.html` clickable and style hover states.
- [x] Implement the slide-out Wiretap Drawer with Envelope, Formatted JSON, and Hexdump viewers.
- [x] Update `proxyctl inspect` to warn and guard against direct `socket` and `uds` packet theft.
- [x] Add automated unit and integration tests in `test/test_wiretap.py` and `test/test_frontend_wiretap_api.py`.
- [x] Update living system architecture and running issues log.
