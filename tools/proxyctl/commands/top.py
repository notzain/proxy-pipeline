"""Live metrics monitor command for proxyctl: tracks pipeline processes and queue depth."""

from __future__ import annotations

import argparse
from pathlib import Path
import subprocess
import sys
import time

from ..core.ui import Colors, colorize, error, info


def register_parser(subparsers: argparse._SubParsersAction) -> None:
    parser = subparsers.add_parser(
        "top",
        help="Display live terminal status of active Proxy handlers.",
        description="Monitors running proxy handler processes, CPU%, memory usage, and health.",
    )
    parser.add_argument(
        "--interval", "-i", type=float, default=1.0, help="Refresh interval in seconds (default: 1.0)."
    )
    parser.set_defaults(func=run_top)


def _get_proxy_processes() -> list[dict[str, str]]:
    """Scan system process table for running proxy handlers."""
    try:
        # ps -eo pid,pcpu,pmem,rss,comm,args
        out = subprocess.check_output(
            ["ps", "-eo", "pid,pcpu,pmem,rss,args"],
            text=True,
            stderr=subprocess.DEVNULL,
        )
    except Exception:
        return []

    lines = out.strip().splitlines()
    if len(lines) <= 1:
        return []

    results = []
    for line in lines[1:]:
        parts = line.split(None, 4)
        if len(parts) < 5:
            continue
        pid, pcpu, pmem, rss, args = parts
        # Match handler binaries (ending with _socket, _file, _uds, _shm, _sim)
        cmd_first = args.split()[0]
        if any(cmd_first.endswith(f"_{b}") for b in ["socket", "file", "uds", "shm", "sim"]):
            results.append({
                "pid": pid,
                "cpu": pcpu,
                "mem": pmem,
                "rss": f"{int(rss) // 1024}MB" if rss.isdigit() else rss,
                "cmd": Path(cmd_first).name,
            })
    return results


def run_top(args: argparse.Namespace) -> int:
    interval = max(0.2, args.interval)
    try:
        while True:
            procs = _get_proxy_processes()
            # Clear screen ANSI
            sys.stdout.write("\033[2J\033[H")
            sys.stdout.write(colorize("Proxyctl Process Monitor (`top`)\n", Colors.BOLD + Colors.CYAN))
            sys.stdout.write(f"Active Proxy Handlers: {len(procs)} | Refresh: {interval}s (Ctrl+C to quit)\n\n")

            header = f"{'PID':<8} {'HANDLER':<30} {'CPU %':<10} {'MEM %':<10} {'RSS':<10}"
            sys.stdout.write(colorize(header, Colors.BOLD) + "\n")
            sys.stdout.write("-" * 72 + "\n")

            if not procs:
                sys.stdout.write(colorize("No active Proxy handler processes found.\n", Colors.DIM))
            else:
                for p in procs:
                    row = f"{p['pid']:<8} {p['cmd']:<30} {p['cpu']:<10} {p['mem']:<10} {p['rss']:<10}"
                    sys.stdout.write(row + "\n")

            sys.stdout.flush()
            time.sleep(interval)
    except KeyboardInterrupt:
        sys.stdout.write("\n")
        return 0
