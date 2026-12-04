"""Run command for proxyctl: orchestrates handler pipelines, simulations, and traces."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from typing import Any, Optional

from ..core.resolver import ResolutionError, resolve_bin_dir
from ..core.ui import Colors, colorize, error, info, success, warn

from proxy_runner import (
    BackendCapabilityContract,
    BackendTraceCapability,
    InteractiveSimulationCoordinator,
    PcapPacket,
    PcapReader,
    TraceDiffError,
    TraceManager,
    generate_handler_config,
    get_backend_capability_contract,
    load_chain_config,
    load_handler_descriptor,
    project_chain_topology,
    publish_topology,
    validate_trace_capability,
)


HANDLER_COLORS = [
    Colors.CYAN,
    Colors.GREEN,
    Colors.YELLOW,
    Colors.MAGENTA,
    Colors.BLUE,
    Colors.WHITE,
]


def register_parser(subparsers: argparse._SubParsersAction) -> None:
    parser = subparsers.add_parser(
        "run",
        help="Run a handler pipeline with synchronized process management and tracing.",
        description="Executes a handler chain definition across any backend, supporting PCAP replay and trace assertions.",
    )
    parser.add_argument("chain_file", type=str, help="Path to the chain configuration file (.toml or .json).")
    parser.add_argument(
        "-p", "--preset", type=str, default=None, help="CMake preset to execute binaries from (e.g. debug, release)."
    )
    parser.add_argument(
        "-B", "--bin-dir", type=str, default=None, help="Explicit path to binary directory."
    )
    parser.add_argument(
        "--backend", type=str, default=None, help="Override backend in configuration (e.g. 'sim', 'file', 'shm', 'socket')."
    )
    parser.add_argument(
        "--pcap", type=str, default=None, help="Path to PCAP capture file to feed into chain ingress."
    )
    parser.add_argument(
        "--work-dir", type=str, default=None, help="Directory to store runtime generated configuration files."
    )
    parser.add_argument(
        "--export-trace", type=str, default=None, help="Path to export normalized execution trace JSON artifact."
    )
    parser.add_argument(
        "--assert-trace", type=str, default=None, help="Path to expected reference execution trace JSON to assert against."
    )
    parser.add_argument(
        "--telemetry-url", type=str, default=None, help="Telemetry collector URL for publishing sanitized topology."
    )
    parser.add_argument(
        "--log-level",
        type=str,
        default=None,
        choices=["trace", "debug", "info", "warn", "error"],
        help="Override logging level for all handlers.",
    )
    parser.add_argument(
        "--external-coordinator",
        action="store_true",
        default=False,
        help="Skip creating an internal simulation coordinator (used when Studio owns the coordinator).",
    )
    parser.set_defaults(func=run_pipeline)


def _signal_process_group(proc: subprocess.Popen, sig: int) -> None:
    if proc.poll() is not None:
        return
    try:
        os.killpg(proc.pid, sig)
    except (ProcessLookupError, PermissionError):
        try:
            proc.send_signal(sig)
        except ProcessLookupError:
            pass


def _stream_output(proc: subprocess.Popen, prefix: str, color: str) -> None:
    if proc.stdout is None:
        return
    prefix_str = colorize(f"[{prefix}] ", color)
    for line in iter(proc.stdout.readline, ""):
        if line:
            print(f"{prefix_str}{line.rstrip()}", flush=True)


def run_pipeline(args: argparse.Namespace) -> int:
    repo_root = Path(__file__).resolve().parent.parent.parent.parent
    tools_dir = repo_root / "tools"
    if str(tools_dir) not in sys.path:
        sys.path.insert(0, str(tools_dir))

    chain_path = Path(args.chain_file)
    if not chain_path.exists():
        error(f"Chain file not found: {chain_path}")
        return 1

    try:
        bin_dir = resolve_bin_dir(preset=args.preset, bin_dir=args.bin_dir, repo_root=repo_root)
    except ResolutionError as ex:
        error(str(ex))
        return 1

    if not bin_dir.is_dir():
        error(f"Binary directory not found: {bin_dir}")
        return 1

    chain_def = load_chain_config(chain_path)
    backend = args.backend
    if (args.pcap or args.export_trace or args.assert_trace) and not backend:
        # Default to deterministic simulation contract when trace assertions or PCAP replay are requested
        backend = "sim"
    if not backend:
        backend = chain_def.get("backend")

    if not backend:
        error("Chain file missing required 'backend' field.")
        return 1

    # Validate backend capability contract against requested flags
    is_trace_assert = bool(args.assert_trace or args.pcap)
    if is_trace_assert:
        contract_err = validate_trace_capability(backend, require_deterministic=True)
        if contract_err:
            error(contract_err)
            return 1

    handlers = chain_def.get("handlers", [])
    if not handlers:
        error("No handlers declared in chain.")
        return 1

    info(f"Preparing pipeline: {chain_path.name} [backend: {backend}, binaryDir: {bin_dir}]")

    owns_work_dir = False
    if args.work_dir:
        work_dir = Path(args.work_dir)
        work_dir.mkdir(parents=True, exist_ok=True)
    else:
        work_dir = Path(tempfile.mkdtemp(prefix="proxyctl_run_", dir="/tmp"))
        owns_work_dir = True

    global_config = chain_def.get("config", {})
    telemetry_config = global_config.get("telemetry", {}) if isinstance(global_config.get("telemetry"), dict) else {}
    collector_url = (
        args.telemetry_url
        or global_config.get("telemetry.collector_url")
        or telemetry_config.get("collector_url")
    )

    # Detect external ingress channels
    has_ingress_channel = False
    for h in handlers:
        desc = load_handler_descriptor(h.get("type", ""), [bin_dir])
        if desc.is_external_ingress:
            has_ingress_channel = True
            break
        in_chs = h.get("input_channels") or ([h.get("input_channel")] if h.get("input_channel") else [])
        for ch in in_chs:
            is_internal = any(ch == other.get("output_channel") for other in handlers if other != h)
            if not is_internal:
                has_ingress_channel = True
                break
        if has_ingress_channel:
            break

    pcap_packets: list[PcapPacket] = []
    if args.pcap:
        if not has_ingress_channel:
            warn(f"Chain '{chain_path.name}' has no external ingress channel. PCAP ignored.")
        else:
            pcap_packets = PcapReader.read_packets(args.pcap)
            info(f"Preloaded {len(pcap_packets)} packet(s) from PCAP: {args.pcap}")

    is_simulation = bool(args.pcap or args.export_trace or args.assert_trace or backend == "sim")
    external_coordinator = bool(getattr(args, "external_coordinator", False))
    coordinator: Optional[InteractiveSimulationCoordinator] = None

    if is_simulation and not external_coordinator:
        coordinator = InteractiveSimulationCoordinator(
            chain_config=chain_def,
            pcap_packets=pcap_packets,
        )

    # Pre-flight check: verify all handler executables exist before spawning any processes.
    missing_bins: list[Path] = []
    for idx, h in enumerate(handlers):
        h_type = h.get("type")
        bin_path = bin_dir / f"{h_type}_{backend}"
        if not bin_path.is_file():
            missing_bins.append(bin_path)
    if missing_bins:
        for bp in missing_bins:
            error(f"Executable not found: {bp}")
        if coordinator:
            coordinator.close()
        if owns_work_dir:
            shutil.rmtree(work_dir, ignore_errors=True)
        return 1

    processes: list[tuple[str, subprocess.Popen]] = []
    threads: list[threading.Thread] = []
    shutdown_done = False

    def shutdown_all() -> None:
        nonlocal shutdown_done
        if shutdown_done:
            return
        shutdown_done = True

        info("Initiating graceful pipeline shutdown (SIGINT)...")
        if coordinator:
            coordinator.close()

        # Signal upstream producers before downstream consumers so in-flight messages drain cleanly.
        for name, proc in processes:
            _signal_process_group(proc, signal.SIGINT)

        deadline = time.time() + 3.0
        for name, proc in processes:
            remaining = max(0.1, deadline - time.time())
            try:
                proc.wait(timeout=remaining)
            except subprocess.TimeoutExpired:
                warn(f"Handler '{name}' did not terminate cleanly. Sending SIGKILL.")
                _signal_process_group(proc, signal.SIGKILL)
                try:
                    proc.wait(timeout=1.0)
                except subprocess.TimeoutExpired:
                    pass

        for t in threads:
            t.join(timeout=1.0)
        if owns_work_dir:
            shutil.rmtree(work_dir, ignore_errors=True)
        success("Pipeline shutdown complete.")

    prev_sigterm = signal.getsignal(signal.SIGTERM)

    def _handle_sigterm(_signum: int, _frame: Any) -> None:
        raise KeyboardInterrupt()

    signal.signal(signal.SIGTERM, _handle_sigterm)

    try:
        # Spawn handlers
        for idx, h in enumerate(handlers):
            h_type = h.get("type")
            h_name = h.get("name", f"{h_type}_{idx}")
            bin_name = f"{h_type}_{backend}"
            bin_path = bin_dir / bin_name

            if not bin_path.is_file():
                error(f"Executable not found: {bin_path}")
                shutdown_all()
                return 1

            config_path = work_dir / f"{h_name}.json"
            conf_content = generate_handler_config(global_config, backend, h)
            config_path.write_text(conf_content, encoding="utf-8")

            env = dict(os.environ)
            if args.log_level:
                env["PROXY_LOG_LEVEL"] = args.log_level

            # Seamless telemetry streaming to local StatsD collector if not already overridden
            env.setdefault("PROXY_TELEMETRY_HOST", "127.0.0.1")
            env.setdefault("PROXY_TELEMETRY_PORT", "8125")

            color = HANDLER_COLORS[idx % len(HANDLER_COLORS)]
            cmd = [str(bin_path), str(config_path)]

            proc = subprocess.Popen(
                cmd,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                bufsize=1,
                preexec_fn=os.setsid,
                env=env,
                cwd=str(repo_root),
            )
            processes.append((h_name, proc))

            t = threading.Thread(
                target=_stream_output,
                args=(proc, h_name, color),
                daemon=True,
            )
            t.start()
            threads.append(t)
            print(colorize(f"  ▶ Spawned handler '{h_name}' (PID: {proc.pid})", color))

        # Publish topology if telemetry configured
        if collector_url:
            try:
                # Ensure chain_def reflects the active running backend override
                chain_def_with_backend = dict(chain_def)
                chain_def_with_backend["backend"] = backend
                topology_doc = project_chain_topology(chain_def_with_backend, chain_path.stem)
                publish_topology(collector_url, topology_doc)
            except Exception as ex:
                warn(f"Could not publish chain topology: {ex}")

        success(f"Pipeline running ({len(processes)} processes). Press Ctrl+C to terminate.")

        if coordinator:
            if backend == "sim":
                coordinator.wait_for_handlers_ready(timeout_sec=5.0)
            else:
                time.sleep(0.2)

            info(f"Running simulation: processing {len(pcap_packets)} packet(s)...")
            start_sim = time.time()
            recorded_events = coordinator.run_to_completion()
            elapsed_sec = time.time() - start_sim
            success(f"Simulation finished in {elapsed_sec:.2f}s with {len(recorded_events)} events.")

            if args.export_trace:
                packets_meta = [p.to_dict() for p in coordinator.pcap_packets]
                TraceManager.save_trace(
                    recorded_events,
                    args.export_trace,
                    chain_config=chain_def,
                    packets=packets_meta,
                )
                success(f"Execution trace saved to: {args.export_trace}")

            if args.assert_trace:
                try:
                    TraceManager.assert_trace_match(recorded_events, args.assert_trace)
                    success(f"Execution trace matches reference: {args.assert_trace}")
                except TraceDiffError as ex:
                    error(f"Trace assertion failed:\n{ex}")
                    shutdown_all()
                    return 2

            shutdown_all()
            return 0

        # Normal monitoring loop
        while True:
            time.sleep(0.5)
            for name, proc in processes:
                ret = proc.poll()
                if ret is not None:
                    if ret != 0:
                        error(f"Handler '{name}' exited with code {ret}")
                    else:
                        info(f"Handler '{name}' completed (exit 0)")
                    shutdown_all()
                    return ret

    except KeyboardInterrupt:
        print("")
        shutdown_all()
        return 0
    except Exception as ex:
        error(f"Pipeline execution error: {ex}")
        shutdown_all()
        return 1
    finally:
        signal.signal(signal.SIGTERM, prev_sigterm)
