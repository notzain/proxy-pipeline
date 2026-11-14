"""Terminal UI and output formatting helpers for proxyctl."""

from __future__ import annotations

import sys


class Colors:
    RESET = "\033[0m"
    BOLD = "\033[1m"
    DIM = "\033[2m"
    RED = "\033[31m"
    GREEN = "\033[32m"
    YELLOW = "\033[33m"
    BLUE = "\033[34m"
    MAGENTA = "\033[35m"
    CYAN = "\033[36m"
    WHITE = "\033[37m"


def _supports_color() -> bool:
    return hasattr(sys.stdout, "isatty") and sys.stdout.isatty()


def colorize(text: str, color: str) -> str:
    if not _supports_color():
        return text
    return f"{color}{text}{Colors.RESET}"


def success(msg: str) -> None:
    print(colorize(f"✔ {msg}", Colors.GREEN))


def info(msg: str) -> None:
    print(colorize(f"ℹ {msg}", Colors.CYAN))


def warn(msg: str) -> None:
    print(colorize(f"⚠ {msg}", Colors.YELLOW), file=sys.stderr)


def error(msg: str) -> None:
    print(colorize(f"✖ [ERROR] {msg}", Colors.RED), file=sys.stderr)
