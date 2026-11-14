"""Studio launcher command for proxyctl: boots the web-based Studio and Telemetry UI."""

from __future__ import annotations

import argparse
from pathlib import Path
import subprocess
import sys

from ..core.resolver import ResolutionError, resolve_bin_dir
from ..core.ui import Colors, colorize, error, info


def register_parser(subparsers: argparse._SubParsersAction) -> None:
    parser = subparsers.add_parser(
        "studio",
        help="Launch the visual Pipeline Studio and Telemetry Dashboard.",
        description="Starts the local web frontend for interactive pipeline building and live monitoring.",
    )
    parser.add_argument("--port", type=int, default=8080, help="HTTP port to bind (default: 8080).")
    parser.add_argument(
        "-p", "--preset", type=str, default=None, help="CMake preset to execute binaries from (e.g. debug, release)."
    )
    parser.add_argument(
        "-B", "--bin-dir", type=str, default=None, help="Explicit path to binary directory."
    )
    parser.add_argument("--no-browser", action="store_true", help="Do not automatically open the browser.")
    parser.set_defaults(func=run_studio)


def run_studio(args: argparse.Namespace) -> int:
    repo_root = Path(__file__).resolve().parent.parent.parent.parent
    frontend_script = repo_root / "tools" / "studio" / "frontend_runner.py"

    if not frontend_script.exists():
        error(f"Frontend runner script not found at {frontend_script}")
        return 1

    try:
        bin_dir = resolve_bin_dir(preset=args.preset, bin_dir=args.bin_dir, repo_root=repo_root)
    except ResolutionError as ex:
        error(str(ex))
        return 1

    if not bin_dir.is_dir():
        error(f"Binary directory not found: {bin_dir}")
        return 1

    cmd = [
        sys.executable,
        str(frontend_script),
        "--port",
        str(args.port),
        "--bin-dir",
        str(bin_dir),
    ]
    if args.no_browser:
        cmd.append("--no-browser")

    info(f"Using binary directory: {bin_dir}")
    info(f"Launching Proxy Visual Studio on http://localhost:{args.port}...")
    try:
        return subprocess.call(cmd)
    except KeyboardInterrupt:
        print(colorize("\nStopped Studio server.", Colors.YELLOW))
        return 0
