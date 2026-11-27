# Feature 016: Docker Compose Chain Packaging (`proxyctl docker`) & Centralized `SocketOps`

## 1. Overview & Problem Statement

Running a multi-handler Proxy chain in Docker containers on a single Ubuntu 22.04 / 24.04 host requires solving two distinct problems:

1. **Container Orchestration & Backend Wiring**:
   - The repository already had a multi-stage `Dockerfile` and `scripts/build-oci.sh` for building individual handler OCI images, but no way to take a declarative `chains/*.toml` file and wire its handlers together in Docker.
   - Each Proxy transport backend requires different container wiring:
     - **`socket`**: Containers have isolated loopback interfaces (`127.0.0.1`), so input channels must bind `0.0.0.0` and output channels must target the downstream Docker Compose service name.
     - **`shm`**: Containers have isolated IPC namespaces and `/dev/shm` by default, so handlers must share an IPC namespace (`ipc: shareable` / `ipc: "service:<leader>"`) and use `/dev/shm/<channel>`.
     - **`file` / `uds`**: Handlers must share a named Docker volume (`proxy_ipc:/var/run/proxy`) for watched directories and Unix domain socket paths.
     - **Ingress / Egress gateways**: Inbound ports (`ingress.port`) must be published via `ports:`, and loopback `egress.dest_host` (`127.0.0.1`) must route to `host.docker.internal` with `host-gateway`.

2. **Hostname Resolution & Centralized POSIX Socket Operations**:
   - `Common::Net::SocketAddress::fromString()` and `SocketOutputChannel` previously only called `inet_pton()`, which rejected Docker Compose service names (e.g., `receiver_udp`) and `host.docker.internal`.
   - Multiple C++ files (`backend/socket`, `backend/sim`, `core/net`, `StatsDExporter`) duplicated `sockaddr_in` / `sockaddr_storage` + `inet_pton` / `toNative()` boilerplate.

---

## 2. Architecture & How It Works

### `proxyctl docker` Bundle Generation

```mermaid
flowchart TD
    Chain["chains/*.toml"] --> Validate["Validate topology & schemas\n(reject inproc / sim)"]
    Validate --> Bins["Stage Linux binaries into bin/\n(or --build-in-docker)"]
    Validate --> Rewrite["Generate & rewrite configs/*.json\n(socket DNS, /dev/shm, /var/run/proxy)"]
    Bins --> Bundle["docker-compose.yml + Dockerfile"]
    Rewrite --> Bundle
    Bundle --> Run["proxyctl docker up\n(or standalone docker compose up)"]
```

### Centralized `SocketAddress` & `SocketOps`

```mermaid
flowchart LR
    Callers["TcpInputChannel / TcpOutputChannel\nSocketInputChannel / SocketOutputChannel\nStatsDExporter / SimBackend"] --> FromStr["SocketAddress::fromString(host, port)\n(inet_pton -> getaddrinfo fallback)"]
    FromStr --> Ops["Common::Net::SocketOps\nbind / connect / sendTo / accept / getLocalAddress"]
    Ops --> POSIX["POSIX sockaddr_storage\n(::bind, ::connect, ::sendto, ::accept, ::getsockname)"]
```

---

## 3. Design Decisions

- **One Parameterized `Dockerfile` Instead of One Per Handler**: Every handler binary accepts a single JSON config path (`ENTRYPOINT ["/app/handler"]`, `CMD ["/app/proxy.conf"]`). Generating one `Dockerfile` with `ARG TARGET` and mounting `./configs/<service>.json:/app/proxy.conf:ro` avoids duplicate image builds when multiple nodes share the same handler type.
- **No `depends_on` Between Producers and Consumers**: All Proxy backends (`file`, `uds`, `shm`, `socket`) handle independent startup cleanly, and `SocketOutputChannel` retries DNS resolution on `send()` if a downstream container is not yet registered. Only `shm` services attach `depends_on: [<first_service>]` because Docker Compose requires the `ipc: "service:<leader>"` container to exist first.
- **`restart: "on-failure"`**: Allows crashed handlers or transient startup races to recover automatically without spinning if a finite handler exits `0`.
- **`Common::Net::SocketOps` Instead of Methods on `SocketAddress`**: Keeps `SocketAddress` a pure, trivially-copyable value type while hiding `sockaddr_storage`, `toNative()`, and `setFromNative()` inside `common/src/net/SocketOps.cpp`. A `std::string_view` overload on `sendTo()` avoids `span<const std::byte>` + `reinterpret_cast` boilerplate for JSON event senders.
- **Standalone Compose Execution**: Generated bundles in `.proxy-docker/<chain_name>/` are self-contained with relative paths so `docker compose up --build` works directly without `proxyctl`.

---

## 4. Concrete Examples

### Generate and Run a Chain in Docker (Ubuntu 22.04 / 24.04)

```bash
# Generate bundle from host-built binaries (add --base-image ubuntu:22.04 if built on 22.04)
./proxyctl docker generate chains/example_udp_forward_chain.toml --preset release

# Start via proxyctl
./proxyctl docker up chains/example_udp_forward_chain.toml --preset release

# Or run standalone without proxyctl
cd .proxy-docker/example_udp_forward_chain
docker compose up --build
```

### Centralized `SocketOps` Usage

```cpp
const auto dest = Common::Net::SocketAddress::fromString(m_telemetryHost, static_cast<std::uint16_t>(m_telemetryPort));
Common::Net::sendTo(m_udpEventFd, dest, json);
```

---

## 5. Checklist

- [x] Implement `proxyctl docker generate|up|down` in `tools/proxyctl/commands/docker.py` and register in `tools/proxyctl/cli.py`.
- [x] Add `chains/example_udp_forward_chain.toml` and align `handler/udp_egress_handler/handler.schema.json` `egress.mode` enum (`"forward"`).
- [x] Remove unused legacy channel aliases and unconditional `sim.handler_name` from `tools/proxy_runner/config.py`.
- [x] Add `getaddrinfo()` fallback to `common/src/net/SocketAddress.cpp`.
- [x] Add `Common::Net::SocketOps` (`common/include/common/net/SocketOps.hpp`, `common/src/net/SocketOps.cpp`) and `SocketAddress` overload in `DatagramSender`.
- [x] Migrate `backend/socket`, `backend/sim`, `core/src/net/Tcp*`, and `core/src/telemetry/StatsDExporter.cpp` to `SocketAddress` + `SocketOps`.
- [x] Add unit tests in `tools/proxyctl/tests/test_docker.py` (18/18 `proxyctl` tests passing, 23/23 `ctest` network/channel tests passing).
- [ ] Smoke-test `docker compose up --build` end-to-end on an Ubuntu 22.04 / 24.04 host with Docker installed.
