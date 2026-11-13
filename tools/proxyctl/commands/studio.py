"""Studio launcher command for proxyctl: boots the web-based Studio and Telemetry UI."""

from __future__ import annotations

import argparse
from pathlib import Path
import subprocess
import sys

from ..core.ui import Colors, colorize, error, info


def register_parser(subparsers: argparse._SubParsersAction) -> None:
    parser = subparsers.add_parser(
        "studio",
        help="Launch the visual Pipeline Studio and Telemetry Dashboard.",
        description="Starts the local web frontend for interactive pipeline building and live monitoring.",
    )
    parser.add_argument("--port", type=int, default=8080, help="HTTP port to bind (default: 8080).")
    parser.add_argument("--no-browser", action="store_true", help="Do not automatically open the browser.")
    parser.set_defaults(func=run_studio)


def run_studio(args: argparse.Namespace) -> int:
    repo_root = Path(__file__).resolve().parent.parent.parent.parent
    frontend_script = repo_root / "scripts" / "frontend_runner.py"

    if not frontend_script.exists():
        error(f"Frontend runner script not found at {frontend_script}")
        return 1

    cmd = [sys.executable, str(frontend_script), "--port", str(args.port)]
    if args.no_browser:
        cmd.append("--no-browser")

    info(f"Launching Proxy Visual Studio on http://localhost:{args.port}...")
    try:
        return subprocess.call(cmd)
    except KeyboardInterrupt:
        print(colorize("\nStopped Studio server.", Colors.YELLOW))
        return 0
