"""Docker packaging and Compose orchestration command for proxyctl."""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import json
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
from typing import Any

from ..core.resolver import ResolutionError, resolve_bin_dir
from ..core.ui import error, info, success, warn


SUPPORTED_DOCKER_BACKENDS = {"socket", "file", "uds", "shm"}
UNSUPPORTED_DOCKER_BACKENDS = {
    "inproc": "in-process memory queues cannot span separate containers.",
    "sim": "simulation mode relies on host-local Unix sockets (/tmp/proxy_sim_events.sock) managed by the Python coordinator.",
}
ELF_MAGIC = b"\x7fELF"
CONTAINER_IPC_DIR = "/var/run/proxy"
CONTAINER_SHM_DIR = "/dev/shm"


@dataclass
class DockerBundleResult:
    """Paths and metadata produced by `proxyctl docker generate`."""

    out_dir: Path
    compose_file: Path
    dockerfile: Path | None
    config_files: dict[str, Path]
    warnings: list[str]


def register_parser(subparsers: argparse._SubParsersAction) -> None:
    docker_parser = subparsers.add_parser(
        "docker",
        help="Generate Dockerfile/Compose wiring and run handler chains in containers.",
        description="Package host-built Linux handler binaries (or build in Docker) and wire them into a Docker Compose chain.",
    )
    docker_sub = docker_parser.add_subparsers(dest="docker_command", required=True)

    for cmd_name, help_text, handler_fn in (
        ("generate", "Generate Dockerfile, rewritten handler configs, and docker-compose.yml for a chain.", _cmd_generate),
        ("up", "Generate Docker bundle and start the chain with docker compose up.", _cmd_up),
    ):
        p = docker_sub.add_parser(cmd_name, help=help_text)
        p.add_argument("chain_file", type=str, help="Path to the chain configuration file (.toml or .json).")
        p.add_argument("-p", "--preset", type=str, default=None, help="CMake preset containing Linux ELF binaries (e.g. release, debug).")
        p.add_argument("-B", "--bin-dir", type=str, default=None, help="Explicit directory containing Linux ELF handler binaries.")
        p.add_argument("-o", "--out-dir", type=str, default=None, help="Output directory for generated Docker artifacts (default: .proxy-docker/<chain_name>).")
        p.add_argument("--base-image", type=str, default="ubuntu:24.04", help="Base runtime image for prebuilt Linux binaries (default: ubuntu:24.04).")
        p.add_argument("--image-prefix", type=str, default="proxy", help="Docker image repository prefix (default: proxy).")
        p.add_argument("--build-in-docker", action="store_true", help="Use the repository's multi-stage Dockerfile instead of copying host binaries.")
        if cmd_name == "up":
            p.add_argument("-d", "--detach", action="store_true", help="Run containers in the background.")
            p.add_argument("--no-build", action="store_true", help="Skip image build before starting containers.")
        p.set_defaults(func=handler_fn)

    down_p = docker_sub.add_parser("down", help="Stop and remove containers and volumes for a generated chain.")
    down_p.add_argument("chain_file", type=str, nargs="?", default=None, help="Path to the chain configuration file (used to infer default --out-dir).")
    down_p.add_argument("-o", "--out-dir", type=str, default=None, help="Directory containing generated docker-compose.yml.")
    down_p.set_defaults(func=_cmd_down)


def is_elf_binary(path: Path) -> bool:
    """Return True if `path` exists and starts with the Linux ELF magic header."""
    try:
        with path.open("rb") as f:
            return f.read(4) == ELF_MAGIC
    except OSError:
        return False


def sanitize_service_name(name: str) -> str:
    """Convert a handler name into a valid Docker Compose service name."""
    cleaned = re.sub(r"[^a-zA-Z0-9_.-]+", "-", name.strip()).strip("-.")
    return cleaned or "handler"


def render_dockerfile(base_image: str = "ubuntu:24.04") -> str:
    """Render a parameterized runtime Dockerfile that packages a host-built Linux ELF binary."""
    return (
        f"FROM {base_image}\n"
        "\n"
        "RUN apt-get update && apt-get install -y --no-install-recommends \\\n"
        "    libstdc++6 \\\n"
        "    ca-certificates \\\n"
        "    && rm -rf /var/lib/apt/lists/*\n"
        "\n"
        "ARG TARGET\n"
        "WORKDIR /app\n"
        "\n"
        "COPY bin/${TARGET} /app/handler\n"
        "RUN chmod +x /app/handler\n"
        "\n"
        'ENTRYPOINT ["/app/handler"]\n'
        'CMD ["/app/proxy.conf"]\n'
    )


def _format_yaml_scalar(value: Any) -> str:
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, (int, float)):
        return str(value)
    s = str(value)
    if (
        s == ""
        or s.lower() in {"true", "false", "null", "yes", "no", "on", "off"}
        or any(ch in s for ch in (":", "#", "{", "}", "[", "]", ",", "&", "*", "?", "|", "-", "<", ">", "=", "!", "%", "@", "`", '"', "'", "\n"))
        or s[0].isdigit()
    ):
        return json.dumps(s)
    return s


def render_compose_yaml(data: dict[str, Any]) -> str:
    """Serialize a nested dict/list structure into clean YAML without external dependencies."""
    lines: list[str] = []

    def _emit(obj: Any, indent: int) -> None:
        pad = "  " * indent
        if isinstance(obj, dict):
            for k, v in obj.items():
                key_str = _format_yaml_scalar(k) if not isinstance(k, str) or ":" in k else k
                if isinstance(v, dict):
                    if not v:
                        lines.append(f"{pad}{key_str}: {{}}")
                    else:
                        lines.append(f"{pad}{key_str}:")
                        _emit(v, indent + 1)
                elif isinstance(v, list):
                    if not v:
                        lines.append(f"{pad}{key_str}: []")
                    else:
                        lines.append(f"{pad}{key_str}:")
                        _emit(v, indent + 1)
                else:
                    lines.append(f"{pad}{key_str}: {_format_yaml_scalar(v)}")
        elif isinstance(obj, list):
            for item in obj:
                if isinstance(item, dict):
                    first = True
                    for k, v in item.items():
                        prefix = f"{pad}- " if first else f"{pad}  "
                        first = False
                        if isinstance(v, (dict, list)) and v:
                            lines.append(f"{prefix}{k}:")
                            _emit(v, indent + 2)
                        else:
                            val_str = "{}" if isinstance(v, dict) else ("[]" if isinstance(v, list) else _format_yaml_scalar(v))
                            lines.append(f"{prefix}{k}: {val_str}")
                else:
                    lines.append(f"{pad}- {_format_yaml_scalar(item)}")

    _emit(data, 0)
    return "\n".join(lines) + "\n"


def _extract_channel_list(handler_spec: dict[str, Any], plural_key: str, singular_key: str) -> list[str]:
    vals = handler_spec.get(plural_key)
    if vals is None and handler_spec.get(singular_key):
        vals = [handler_spec[singular_key]]
    if isinstance(vals, str):
        return [s.strip() for s in vals.split(",") if s.strip()]
    if isinstance(vals, list):
        return [str(v).strip() for v in vals if str(v).strip()]
    return []


def _collect_all_output_channels(handler_spec: dict[str, Any]) -> list[str]:
    out = _extract_channel_list(handler_spec, "output_channels", "output_channel")
    if handler_spec.get("reject_channel"):
        out.append(str(handler_spec["reject_channel"]).strip())
    h_cfg = handler_spec.get("config", {})
    if isinstance(h_cfg, dict):
        def_out = h_cfg.get("route.default_output")
        if isinstance(def_out, str) and def_out.strip():
            out.append(def_out.strip())
        for k, v in h_cfg.items():
            if k.startswith("route.rule.") and k.endswith(".target") and isinstance(v, str) and v.strip():
                out.append(v.strip())
    return list(dict.fromkeys(out))


def _rewrite_path_into(base_dir: str, raw_path: str, fallback_name: str) -> str:
    name = Path(raw_path).name if raw_path else fallback_name
    return f"{base_dir}/{name}"


def _rewrite_config_for_docker(
    cfg: dict[str, Any],
    backend: str,
    handler_spec: dict[str, Any],
    channel_consumers: dict[str, list[str]],
    warnings: list[str],
) -> tuple[list[str], list[str], bool]:
    """Rewrite parsed handler config JSON for container execution.

    Returns (exposed_internal_ports, published_ingress_ports, uses_host_gateway).
    """
    exposed_ports: list[str] = []
    published_ports: list[str] = []
    uses_host_gateway = False

    in_channels = _extract_channel_list(handler_spec, "input_channels", "input_channel")
    out_channels = _collect_all_output_channels(handler_spec)

    if backend == "socket":
        channels_tbl = cfg.setdefault("channel", {})
        for ch in in_channels:
            ch_tbl = channels_tbl.setdefault(ch, {})
            if ch_tbl.get("host") in (None, "", "127.0.0.1", "localhost"):
                ch_tbl["host"] = "0.0.0.0"
            port = ch_tbl.get("port", cfg.get("socket", {}).get("port") if isinstance(cfg.get("socket"), dict) else None)
            if port:
                port_entry = f"{int(port)}/udp"
                if port_entry not in exposed_ports:
                    exposed_ports.append(port_entry)

        for ch in out_channels:
            ch_tbl = channels_tbl.setdefault(ch, {})
            consumers = channel_consumers.get(ch, [])
            if consumers:
                if len(consumers) > 1:
                    warnings.append(
                        f"Channel '{ch}' has multiple consumers {consumers} on socket backend; "
                        f"UDP dest_host will target '{consumers[0]}'."
                    )
                ch_tbl["dest_host"] = consumers[0]
            elif ch_tbl.get("dest_host") in ("127.0.0.1", "localhost"):
                ch_tbl["dest_host"] = "host.docker.internal"
                uses_host_gateway = True

    elif backend in ("file", "uds", "shm"):
        target_dir = CONTAINER_SHM_DIR if backend == "shm" else CONTAINER_IPC_DIR
        backend_tbl = cfg.setdefault(backend, {})
        if "path" in backend_tbl:
            backend_tbl["path"] = _rewrite_path_into(target_dir, str(backend_tbl["path"]), f"{backend}_default")
        elif backend == "file":
            backend_tbl["path"] = f"{target_dir}/default"

        if "dest_path" in backend_tbl:
            backend_tbl["dest_path"] = _rewrite_path_into(target_dir, str(backend_tbl["dest_path"]), f"{backend}_dest")

        channels_tbl = cfg.setdefault("channel", {})
        for ch in dict.fromkeys(in_channels + out_channels):
            ch_tbl = channels_tbl.setdefault(ch, {})
            if "path" in ch_tbl:
                ch_tbl["path"] = _rewrite_path_into(target_dir, str(ch_tbl["path"]), ch)
            else:
                ch_tbl["path"] = f"{target_dir}/{ch}"
            if "dest_path" in ch_tbl:
                ch_tbl["dest_path"] = _rewrite_path_into(target_dir, str(ch_tbl["dest_path"]), ch)

    if isinstance(cfg.get("ingress"), dict):
        ing = cfg["ingress"]
        if ing.get("host") in (None, "", "127.0.0.1", "localhost"):
            ing["host"] = "0.0.0.0"
        if ing.get("port"):
            port = int(ing["port"])
            proto = "udp" if "udp" in str(handler_spec.get("type", "")) else "tcp"
            published_ports.append(f"{port}:{port}/{proto}")

    if isinstance(cfg.get("egress"), dict):
        eg = cfg["egress"]
        if eg.get("dest_host") in ("127.0.0.1", "localhost"):
            eg["dest_host"] = "host.docker.internal"
            uses_host_gateway = True

    return exposed_ports, published_ports, uses_host_gateway


def generate_docker_bundle(
    chain_path: Path,
    repo_root: Path,
    out_dir: Path | None = None,
    preset: str | None = None,
    bin_dir: str | Path | None = None,
    base_image: str = "ubuntu:24.04",
    image_prefix: str = "proxy",
    build_in_docker: bool = False,
) -> DockerBundleResult:
    """Validate a chain and generate Docker Compose wiring, configs, and runtime Dockerfile."""
    tools_dir = repo_root / "tools"
    if str(tools_dir) not in sys.path:
        sys.path.insert(0, str(tools_dir))

    from proxy_runner.config import generate_handler_config, load_chain_config
    from proxy_runner.schema_validator import discover_handler_schemas, validate_chain_topology

    if not chain_path.is_file():
        raise FileNotFoundError(f"Chain file not found: {chain_path}")

    chain_cfg = load_chain_config(chain_path)
    backend = chain_cfg.get("backend")
    if not backend:
        raise ValueError("Chain file missing required 'backend' field.")
    if backend in UNSUPPORTED_DOCKER_BACKENDS:
        raise ValueError(
            f"Backend '{backend}' cannot run across Docker containers: {UNSUPPORTED_DOCKER_BACKENDS[backend]}"
        )
    if backend not in SUPPORTED_DOCKER_BACKENDS:
        raise ValueError(f"Unsupported backend '{backend}' for Docker generation.")

    schemas = discover_handler_schemas([repo_root / "handler"])
    validation = validate_chain_topology(chain_cfg, schemas)
    if not validation.get("valid", True) or validation.get("errors"):
        errs = "\n  - ".join(validation.get("errors", []))
        raise ValueError(f"Chain topology validation failed:\n  - {errs}")

    handlers: list[dict[str, Any]] = chain_cfg.get("handlers", [])
    if not handlers:
        raise ValueError("Chain defines no handlers.")

    warnings: list[str] = list(validation.get("warnings", []))
    if backend == "shm":
        warnings.append(
            "SHM backend in Docker runs on a single host only (shared /dev/shm IPC namespace) and cannot span machines."
        )

    chain_slug = sanitize_service_name(chain_path.stem)
    resolved_out = (out_dir or (repo_root / ".proxy-docker" / chain_slug)).resolve()
    configs_dir = resolved_out / "configs"
    resolved_out.mkdir(parents=True, exist_ok=True)
    configs_dir.mkdir(parents=True, exist_ok=True)

    unique_targets: set[str] = {
        f"{str(h.get('type', '')).strip()}_{backend}"
        for h in handlers
        if str(h.get("type", "")).strip()
    }

    dockerfile_path: Path | None = None
    if not build_in_docker:
        resolved_bin_dir = resolve_bin_dir(preset=preset, bin_dir=bin_dir, repo_root=repo_root)
        if not resolved_bin_dir.is_dir():
            raise FileNotFoundError(f"Binary directory does not exist: {resolved_bin_dir}")

        staged_bin_dir = resolved_out / "bin"
        staged_bin_dir.mkdir(parents=True, exist_ok=True)
        for target in sorted(unique_targets):
            src_bin = resolved_bin_dir / target
            if not src_bin.is_file():
                raise FileNotFoundError(f"Missing required handler binary: {src_bin}")
            shutil.copy2(src_bin, staged_bin_dir / target)

        dockerfile_path = resolved_out / "Dockerfile"
        dockerfile_path.write_text(render_dockerfile(base_image=base_image), encoding="utf-8")

    service_names: list[str] = []
    channel_consumers: dict[str, list[str]] = {}
    for idx, h in enumerate(handlers):
        svc = sanitize_service_name(str(h.get("name") or f"{h.get('type', 'handler')}_{idx + 1}"))
        service_names.append(svc)
        for ch in _extract_channel_list(h, "input_channels", "input_channel"):
            channel_consumers.setdefault(ch, []).append(svc)

    global_config = chain_cfg.get("config", {})
    services: dict[str, Any] = {}
    config_files: dict[str, Path] = {}
    needs_ipc_volume = backend in ("file", "uds")
    first_service = service_names[0]

    for idx, h in enumerate(handlers):
        svc = service_names[idx]
        h_type = str(h["type"]).strip()
        target = f"{h_type}_{backend}"

        cfg_dict = json.loads(generate_handler_config(global_config, backend, h))
        exposed_ports, published_ports, uses_host_gateway = _rewrite_config_for_docker(
            cfg=cfg_dict,
            backend=backend,
            handler_spec=h,
            channel_consumers=channel_consumers,
            warnings=warnings,
        )

        cfg_path = configs_dir / f"{svc}.json"
        cfg_path.write_text(json.dumps(cfg_dict, indent=2) + "\n", encoding="utf-8")
        config_files[svc] = cfg_path

        if build_in_docker:
            build_block: dict[str, Any] = {
                "context": str(repo_root.resolve()),
                "dockerfile": "Dockerfile",
                "args": {"TARGET": target},
            }
        else:
            build_block = {
                "context": ".",
                "dockerfile": "Dockerfile",
                "args": {"TARGET": target},
            }

        volumes = [f"./configs/{svc}.json:/app/proxy.conf:ro"]
        if needs_ipc_volume:
            volumes.append(f"proxy_ipc:{CONTAINER_IPC_DIR}")
        if backend == "shm":
            volumes.append(f"proxy_shm:{CONTAINER_SHM_DIR}")

        svc_def: dict[str, Any] = {
            "image": f"{image_prefix}/{target}:latest",
            "build": build_block,
            "volumes": volumes,
            "networks": ["proxy_net"],
            "restart": "on-failure",
        }
        if exposed_ports:
            svc_def["expose"] = exposed_ports
        if published_ports:
            svc_def["ports"] = published_ports
        if uses_host_gateway:
            svc_def["extra_hosts"] = ["host.docker.internal:host-gateway"]

        services[svc] = svc_def

    compose_dict: dict[str, Any] = {
        "services": services,
        "networks": {"proxy_net": {"driver": "bridge"}},
    }
    compose_volumes: dict[str, Any] = {}
    if needs_ipc_volume:
        compose_volumes["proxy_ipc"] = {}
    if backend == "shm":
        compose_volumes["proxy_shm"] = {
            "driver": "local",
            "driver_opts": {
                "type": "tmpfs",
                "device": "tmpfs",
            },
        }
    if compose_volumes:
        compose_dict["volumes"] = compose_volumes

    compose_file = resolved_out / "docker-compose.yml"
    compose_file.write_text(render_compose_yaml(compose_dict), encoding="utf-8")

    return DockerBundleResult(
        out_dir=resolved_out,
        compose_file=compose_file,
        dockerfile=dockerfile_path,
        config_files=config_files,
        warnings=warnings,
    )


def _detect_compose_cmd() -> list[str] | None:
    if shutil.which("docker"):
        try:
            res = subprocess.run(["docker", "compose", "version"], capture_output=True, text=True)
            if res.returncode == 0:
                return ["docker", "compose"]
        except OSError:
            pass
    if shutil.which("docker-compose"):
        return ["docker-compose"]
    return None


def _cmd_generate(args: argparse.Namespace) -> int:
    repo_root = Path(__file__).resolve().parent.parent.parent.parent
    chain_path = Path(args.chain_file)
    out_dir = Path(args.out_dir) if args.out_dir else None
    try:
        res = generate_docker_bundle(
            chain_path=chain_path,
            repo_root=repo_root,
            out_dir=out_dir,
            preset=args.preset,
            bin_dir=args.bin_dir,
            base_image=args.base_image,
            image_prefix=args.image_prefix,
            build_in_docker=args.build_in_docker,
        )
    except (FileNotFoundError, ValueError, ResolutionError) as ex:
        error(str(ex))
        return 1

    for w in res.warnings:
        warn(w)

    success(f"Generated Docker Compose bundle in: {res.out_dir}")
    info(f"  Compose file: {res.compose_file}")
    if res.dockerfile:
        info(f"  Dockerfile:   {res.dockerfile}")
    info(f"  Configs:      {len(res.config_files)} handler config(s)")
    print(f"\nNext:\n  docker compose -f {res.compose_file} up --build")
    return 0


def _cmd_up(args: argparse.Namespace) -> int:
    repo_root = Path(__file__).resolve().parent.parent.parent.parent
    chain_path = Path(args.chain_file)
    out_dir = Path(args.out_dir) if args.out_dir else None

    try:
        res = generate_docker_bundle(
            chain_path=chain_path,
            repo_root=repo_root,
            out_dir=out_dir,
            preset=args.preset,
            bin_dir=args.bin_dir,
            base_image=args.base_image,
            image_prefix=args.image_prefix,
            build_in_docker=args.build_in_docker,
        )
    except (FileNotFoundError, ValueError, ResolutionError) as ex:
        error(str(ex))
        return 1

    for w in res.warnings:
        warn(w)

    compose_cmd = _detect_compose_cmd()
    if not compose_cmd:
        error("Neither 'docker compose' nor 'docker-compose' was found in PATH.")
        return 1

    cmd = [*compose_cmd, "-f", str(res.compose_file), "up"]
    if not args.no_build:
        cmd.append("--build")
    if args.detach:
        cmd.append("-d")

    info(f"Starting Docker chain: {' '.join(cmd)}")
    proc = subprocess.Popen(cmd)

    def _forward_sigint(_sig: int, _frame: Any) -> None:
        if proc.poll() is None:
            proc.send_signal(signal.SIGINT)

    prev_handler = signal.signal(signal.SIGINT, _forward_sigint)
    try:
        return proc.wait()
    finally:
        signal.signal(signal.SIGINT, prev_handler)


def _cmd_down(args: argparse.Namespace) -> int:
    repo_root = Path(__file__).resolve().parent.parent.parent.parent
    if args.out_dir:
        out_dir = Path(args.out_dir).resolve()
    elif args.chain_file:
        chain_slug = sanitize_service_name(Path(args.chain_file).stem)
        out_dir = (repo_root / ".proxy-docker" / chain_slug).resolve()
    else:
        error("Provide either <chain_file> or --out-dir.")
        return 1

    compose_file = out_dir / "docker-compose.yml"
    if not compose_file.is_file():
        error(f"Compose file not found: {compose_file}")
        return 1

    compose_cmd = _detect_compose_cmd()
    if not compose_cmd:
        error("Neither 'docker compose' nor 'docker-compose' was found in PATH.")
        return 1

    cmd = [*compose_cmd, "-f", str(compose_file), "down", "-v"]
    info(f"Stopping Docker chain: {' '.join(cmd)}")
    return subprocess.run(cmd).returncode
