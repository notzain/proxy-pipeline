"""CLI entry point and command router for proxyctl."""

from __future__ import annotations

import argparse
import sys

from .commands import benchmark, docker, inspect, run, studio, top, validate
from .core.ui import Colors, colorize


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="proxyctl",
        description="Proxy Unified Developer and Operations Control Plane.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    subparsers = parser.add_subparsers(dest="command", required=True)

    validate.register_parser(subparsers)
    run.register_parser(subparsers)
    inspect.register_parser(subparsers)
    benchmark.register_parser(subparsers)
    top.register_parser(subparsers)
    studio.register_parser(subparsers)
    docker.register_parser(subparsers)

    if argv is None:
        argv = sys.argv[1:]

    if not argv:
        parser.print_help()
        return 0

    args = parser.parse_args(argv)
    if hasattr(args, "func"):
        return args.func(args)

    parser.print_help()
    return 0


if __name__ == "__main__":
    sys.exit(main())
