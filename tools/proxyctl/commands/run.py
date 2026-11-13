"""Run command for proxyctl: orchestrates handler pipelines with signal propagation and clean multiplexed logging."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import threading
import time

from ..core.resolver import ResolutionError, resolve_bin_dir
from ..core.ui import Colors, colorize, error, info, success, warn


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
        help="Run a handler pipeline with synchronized process management.",
        description="Executes a handler chain definition across the configured transport backend.",
    )
    parser.add_argument("chain_file", type=str, help="Path to the chain configuration file (.toml or .json).")
    parser.add_argument(
        "-p", "--preset", type=str, default=None, help="CMake preset to execute binaries from (e.g. debug, release)."
    )
    parser.add_argument(
        "-B", "--bin-dir", type=str, default=None, help="Explicit path to binary directory."
    )
    parser.add_argument(
        "--log-level",
        type=str,
        default=None,
        choices=["trace", "debug", "info", "warn", "error"],
        help="Override logging level for all handlers.",
    )
    parser.add_argument(
        "--daemon",
        action="store_true",
        help="Run process group in background detached mode.",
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
    scripts_dir = repo_root / "scripts"
    if str(scripts_dir) not in sys.path:
        sys.path.insert(0, str(scripts_dir))

    from proxy_runner.config import generate_handler_config, load_chain_config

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

    chain_cfg = load_chain_config(chain_path)
    backend = chain_cfg.get("backend")
    handlers = chain_cfg.get("handlers", [])

    if not backend:
        error("Chain file missing required 'backend' field.")
        return 1
    if not handlers:
        error("No handlers declared in chain.")
        return 1

    info(f"Preparing pipeline: {chain_path.name} [backend: {backend}, preset/bin: {bin_dir.name}]")

    temp_dir = tempfile.TemporaryDirectory(prefix="proxyctl_run_")
    temp_path = Path(temp_dir.name)

    processes: list[tuple[str, subprocess.Popen]] = []
    threads: list[threading.Thread] = []

    def shutdown_all() -> None:
        info("Initiating graceful pipeline shutdown (SIGINT)...")
        for name, proc in reversed(processes):
            _signal_process_group(proc, signal.SIGINT)

        deadline = time.time() + 3.0
        for name, proc in processes:
            remaining = max(0.1, deadline - time.time())
            try:
                proc.wait(timeout=remaining)
            except subprocess.TimeoutExpired:
                warn(f"Handler '{name}' did not terminate cleanly. Sending SIGKILL.")
                _signal_process_group(proc, signal.SIGKILL)

        for t in threads:
            t.join(timeout=1.0)
        temp_dir.cleanup()
        success("Pipeline shutdown complete.")

    try:
        # Generate configs and spawn each handler
        for idx, h in enumerate(handlers):
            h_type = h.get("type")
            h_name = h.get("name", f"{h_type}_{idx}")
            bin_name = f"{h_type}_{backend}"
            bin_path = bin_dir / bin_name

            if not bin_path.is_file():
                error(f"Executable not found: {bin_path}")
                shutdown_all()
                return 1

            config_path = temp_path / f"{h_name}.json"
            generate_handler_config(chain_cfg, h, config_path)

            env = dict(os.environ)
            if args.log_level:
                env["PROXY_LOG_LEVEL"] = args.log_level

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

        success(f"Pipeline running ({len(processes)} processes). Press Ctrl+C to terminate.")

        # Monitor loop
        while True:
            time.sleep(0.5)
            for name, proc in processes:
                ret = proc.poll()
                if ret is not None:
                    if ret != 0:
                        error(f"Handler '{name}' exited unexpectedly with code {ret}")
                    else:
                        info(f"Handler '{name}' completed successfully (exit 0)")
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
