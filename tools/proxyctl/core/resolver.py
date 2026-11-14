"""Core binary directory and preset resolver for proxyctl."""

from __future__ import annotations

import os
import sys
from pathlib import Path


class ResolutionError(RuntimeError):
    """Raised when the binary directory or build preset cannot be resolved."""


def resolve_bin_dir(
    preset: str | None = None,
    bin_dir: str | Path | None = None,
    repo_root: Path | None = None,
    environ: dict[str, str] | None = None,
) -> Path:
    """Resolve the binary directory using strict precedence without hidden heuristics:

    1. Explicit bin_dir argument (--bin-dir / -B)
    2. Explicit preset argument (--preset / -p) -> repo_root / build / <preset> / bin
    3. PROXY_BIN_DIR environment variable
    4. PROXY_PRESET environment variable -> repo_root / build / <preset> / bin
    5. ResolutionError if none are specified.
    """
    if repo_root is None:
        # tools/proxyctl/core/resolver.py -> repo_root is 3 parents up
        repo_root = Path(__file__).resolve().parent.parent.parent.parent

    env = os.environ if environ is None else environ

    # 1. Explicit bin_dir
    if bin_dir:
        resolved = Path(bin_dir).resolve()
        return resolved

    # 2. Explicit preset
    if preset:
        preset_clean = preset.strip()
        if not preset_clean:
            raise ResolutionError("Preset name cannot be empty.")
        return (repo_root / "build" / preset_clean / "bin").resolve()

    # 3. Environment variable PROXY_BIN_DIR
    env_bin = env.get("PROXY_BIN_DIR")
    if env_bin and env_bin.strip():
        return Path(env_bin.strip()).resolve()

    # 4. Environment variable PROXY_PRESET
    env_preset = env.get("PROXY_PRESET")
    if env_preset and env_preset.strip():
        return (repo_root / "build" / env_preset.strip() / "bin").resolve()

    # 5. Strict Error
    raise ResolutionError(
        "No build preset or binary directory specified.\n"
        "Please provide one of the following:\n"
        "  • CLI flag:    --preset <name> (e.g. -p debug) or --bin-dir <path>\n"
        "  • Environment: export PROXY_PRESET=debug"
    )
