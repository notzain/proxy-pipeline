"""Validation command for proxyctl: verifies topology, schema contracts, and binary availability."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import sys

from ..core.resolver import ResolutionError, resolve_bin_dir
from ..core.ui import Colors, colorize, error, info, success, warn


def register_parser(subparsers: argparse._SubParsersAction) -> None:
    parser = subparsers.add_parser(
        "validate",
        help="Validate handler chain topology, schemas, and binary availability.",
        description="Pre-flight validation of chain configuration, channel mappings, and binary presence.",
    )
    parser.add_argument("chain_file", type=str, help="Path to the chain configuration file (.toml or .json).")
    parser.add_argument(
        "-p", "--preset", type=str, default=None, help="Optional CMake preset to verify binaries against (e.g. debug, release)."
    )
    parser.add_argument(
        "-B", "--bin-dir", type=str, default=None, help="Explicit path to binary directory."
    )
    parser.add_argument(
        "--check-binaries", action="store_true", help="Enforce verification of compiled handler binaries."
    )
    parser.set_defaults(func=run_validate)


def run_validate(args: argparse.Namespace) -> int:
    repo_root = Path(__file__).resolve().parent.parent.parent.parent
    tools_dir = repo_root / "tools"
    if str(tools_dir) not in sys.path:
        sys.path.insert(0, str(tools_dir))

    from proxy_runner.config import load_chain_config
    from proxy_runner.schema_validator import discover_handler_schemas, validate_chain_topology

    chain_path = Path(args.chain_file)
    if not chain_path.exists():
        error(f"Chain file not found: {chain_path}")
        return 1

    info(f"Validating chain configuration: {chain_path.name}")

    # 1. Load chain configuration
    try:
        chain_cfg = load_chain_config(chain_path)
    except Exception as ex:
        error(f"Failed to parse chain configuration: {ex}")
        return 1

    backend = chain_cfg.get("backend")
    if not backend:
        error("Chain file missing required 'backend' field.")
        return 1

    handlers = chain_cfg.get("handlers", [])
    if not handlers:
        warn("Chain defines no handlers.")

    # 2. Validate topology and schema contracts
    schemas = discover_handler_schemas([repo_root / "handler"])
    validation_res = validate_chain_topology(chain_cfg, schemas)
    topology_errors = validation_res.get("errors", [])
    if not validation_res.get("valid", True) or topology_errors:
        error(f"Chain topology validation failed with {len(topology_errors)} error(s):")
        for err in topology_errors:
            print(f"  • {err}", file=sys.stderr)
        return 1

    topology_warnings = validation_res.get("warnings", [])
    for w in topology_warnings:
        warn(w)

    success("Channel topology and schema contracts valid.")

    # 3. Optional binary presence check (only if preset/bin-dir passed or --check-binaries)
    has_preset_intent = bool(
        args.preset
        or args.bin_dir
        or args.check_binaries
        or os.getenv("PROXY_PRESET")
        or os.getenv("PROXY_BIN_DIR")
    )

    if not has_preset_intent:
        print(colorize("\n✔ Chain configuration valid.", Colors.BOLD + Colors.GREEN))
        return 0

    try:
        bin_dir = resolve_bin_dir(preset=args.preset, bin_dir=args.bin_dir, repo_root=repo_root)
    except ResolutionError as ex:
        error(str(ex))
        return 1

    info(f"Verifying binaries in: {bin_dir}")
    if not bin_dir.is_dir():
        error(f"Binary directory does not exist: {bin_dir}")
        preset_name = args.preset or "debug"
        print(f"\nTo configure and build with CMake:\n  cmake --preset {preset_name}\n  cmake --build --preset {preset_name}\n", file=sys.stderr)
        return 1

    missing_binaries = []
    for h in handlers:
        h_type = h.get("type")
        if not h_type:
            continue
        bin_name = f"{h_type}_{backend}"
        bin_path = bin_dir / bin_name
        if not bin_path.is_file():
            missing_binaries.append((h_type, bin_name))

    if missing_binaries:
        error(f"Missing {len(missing_binaries)} required handler binary(ies):")
        preset_hint = args.preset or "<preset>"
        for h_type, bin_name in missing_binaries:
            print(f"  ✖ {bin_name} (handler: {h_type})", file=sys.stderr)
        print(f"\nTo build them using CMake:", file=sys.stderr)
        for _, bin_name in missing_binaries:
            print(f"  cmake --build --preset {preset_hint} --target {bin_name}", file=sys.stderr)
        return 1

    success(f"All {len(handlers)} handler binaries verified in {bin_dir.name}/.")
    print(colorize("\n✔ Pre-flight validation passed successfully.", Colors.BOLD + Colors.GREEN))
    return 0
