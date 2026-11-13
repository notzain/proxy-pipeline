"""Inspect command for proxyctl: snoops live channel messages and decodes payloads."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import select
import socket
import sys
import time

from ..core.envelope import DecodedEnvelope, unpack_envelope
from ..core.ui import Colors, colorize, error, info, warn


def register_parser(subparsers: argparse._SubParsersAction) -> None:
    parser = subparsers.add_parser(
        "inspect",
        help="Snoop and inspect live message traffic on a channel.",
        description="Listens on a channel and displays raw, hex, JSON, or EnvelopeHeader-decoded traffic.",
    )
    parser.add_argument("channel", type=str, help="Channel identifier or path (e.g. 127.0.0.1:9001 or channel directory).")
    parser.add_argument(
        "-b", "--backend", type=str, default="socket", choices=["socket", "file", "uds"],
        help="Backend transport mechanism (default: socket).",
    )
    parser.add_argument(
        "-f", "--format", type=str, default="envelope", choices=["envelope", "hex", "json", "raw"],
        help="Output display format (default: envelope).",
    )
    parser.add_argument(
        "-n", "--count", type=int, default=0, help="Number of messages to capture before exiting (0 = infinite)."
    )
    parser.set_defaults(func=run_inspect)


def _format_hex(data: bytes) -> str:
    lines = []
    for i in range(0, len(data), 16):
        chunk = data[i : i + 16]
        hex_bytes = " ".join(f"{b:02x}" for b in chunk)
        ascii_chars = "".join(chr(b) if 32 <= b < 127 else "." for b in chunk)
        lines.append(f"{i:08x}  {hex_bytes:<48}  |{ascii_chars}|")
    return "\n".join(lines)


def _print_message(msg_bytes: bytes, fmt: str, index: int) -> None:
    print(colorize(f"--- [Message #{index} ({len(msg_bytes)} bytes)] ---", Colors.BOLD + Colors.CYAN))

    if fmt == "raw":
        try:
            print(msg_bytes.decode("utf-8", errors="replace"))
        except Exception:
            print(msg_bytes)
    elif fmt == "hex":
        print(_format_hex(msg_bytes))
    elif fmt == "json":
        try:
            parsed = json.loads(msg_bytes.decode("utf-8"))
            print(json.dumps(parsed, indent=2))
        except Exception:
            # Fallback if wrapped in envelope
            env = unpack_envelope(msg_bytes)
            if env and env.is_valid_magic:
                try:
                    parsed = json.loads(env.payload.decode("utf-8"))
                    print(json.dumps(parsed, indent=2))
                    return
                except Exception:
                    pass
            print(colorize("Failed to parse payload as JSON. Raw hex view:", Colors.YELLOW))
            print(_format_hex(msg_bytes))
    elif fmt == "envelope":
        env = unpack_envelope(msg_bytes)
        if env and env.is_valid_magic:
            print(colorize(f"  Magic:       0x{env.magic:04X} ({'OK' if env.is_valid_magic else 'INVALID'})", Colors.GREEN))
            print(f"  Version:     {env.version}")
            print(f"  Protocol:    {env.protocol}")
            print(f"  Timestamp:   {env.timestamp_ns} ns ({env.timestamp_dt.isoformat()})")
            print(f"  Metadata:    {env.metadata_length} bytes")
            print(f"  Payload:     {env.payload_length} bytes")
            print(colorize("  Payload content:", Colors.BOLD))
            try:
                text = env.payload.decode("utf-8")
                print(f"    {text.strip()}")
            except Exception:
                print(_format_hex(env.payload))
        else:
            print(colorize("Not an EnvelopeHeader frame. Raw payload hex:", Colors.YELLOW))
            print(_format_hex(msg_bytes))
    print()


def run_inspect(args: argparse.Namespace) -> int:
    backend = args.backend
    target = args.channel
    fmt = args.format
    count = args.count

    info(f"Inspecting channel '{target}' [backend: {backend}, format: {fmt}]")

    captured = 0

    if backend == "socket":
        # Format host:port or port
        if ":" in target:
            host, port_str = target.split(":", 1)
            port = int(port_str)
        else:
            host = "127.0.0.1"
            port = int(target)

        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            sock.bind((host, port))
        except Exception as ex:
            error(f"Failed to bind UDP socket on {host}:{port}: {ex}")
            return 1

        info(f"Listening for UDP datagrams on {host}:{port}... (Ctrl+C to stop)")
        try:
            while True:
                data, addr = sock.recvfrom(65535)
                captured += 1
                _print_message(data, fmt, captured)
                if count and captured >= count:
                    break
        except KeyboardInterrupt:
            print()
            info(f"Stopped inspection. Captured {captured} message(s).")
        finally:
            sock.close()
        return 0

    elif backend == "file":
        path = Path(target)
        if not path.exists():
            error(f"Path does not exist: {path}")
            return 1

        info(f"Watching directory/file: {path}... (Ctrl+C to stop)")
        seen_files: set[Path] = set()

        try:
            while True:
                if path.is_file():
                    with open(path, "rb") as f:
                        data = f.read()
                    captured += 1
                    _print_message(data, fmt, captured)
                    break
                elif path.is_dir():
                    for f in sorted(path.glob("*")):
                        if f.is_file() and f not in seen_files:
                            seen_files.add(f)
                            captured += 1
                            with open(f, "rb") as fh:
                                data = fh.read()
                            _print_message(data, fmt, captured)
                            if count and captured >= count:
                                return 0
                time.sleep(0.2)
        except KeyboardInterrupt:
            print()
            info(f"Stopped inspection. Captured {captured} message(s).")
        return 0

    else:
        error(f"Backend '{backend}' inspection is not yet implemented.")
        return 1
