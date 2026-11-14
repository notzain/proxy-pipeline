"""Inspect command for proxyctl: snoops live channel messages and decodes payloads."""

from __future__ import annotations

import argparse
import json
import mmap
import os
from pathlib import Path
import select
import socket
import struct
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
    parser.add_argument(
        "channel",
        nargs="?",
        default=None,
        type=str,
        help="Channel identifier, path, or chain file (e.g. 127.0.0.1:9001, /tmp/shm.dat, or chains/example_shm_chain.toml). If omitted, auto-detects from the running chain.",
    )
    parser.add_argument(
        "-c", "--chain", type=str, default=None,
        help="Path to chain configuration TOML file to auto-detect channels and backend from.",
    )
    parser.add_argument(
        "-b", "--backend", type=str, default=None, choices=["socket", "file", "uds", "shm"],
        help="Backend transport mechanism (default: auto-detected from chain or 'socket').",
    )
    parser.add_argument(
        "-f", "--format", type=str, default="envelope", choices=["envelope", "hex", "json", "raw"],
        help="Output display format (default: envelope).",
    )
    parser.add_argument(
        "-n", "--count", type=int, default=0, help="Number of messages to capture before exiting (0 = infinite)."
    )
    parser.add_argument(
        "-i", "--interactive", action="store_true",
        help="Launch interactive terminal selector to choose from detected channels.",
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


def _discover_running_chain() -> Optional[Path]:
    """Query Studio runner status API if alive to detect currently active chain."""
    try:
        import urllib.request
        resp_bytes = urllib.request.urlopen("http://127.0.0.1:8080/api/runner/status", timeout=0.3).read()
        status_data = json.loads(resp_bytes.decode("utf-8"))
        if status_data.get("state") == "running" and status_data.get("configPath"):
            cand = Path(status_data["configPath"])
            if cand.is_file():
                return cand.resolve()
            # Try repo root relative
            repo_cand = Path(__file__).resolve().parent.parent.parent.parent / cand
            if repo_cand.is_file():
                return repo_cand.resolve()
    except Exception:
        pass
    return None


def _resolve_chain_channels(chain_path: Path) -> list[tuple[str, str, str, str]]:
    """
    Parse a chain configuration file to discover its channels and backend.
    Returns list of (channel_name, backend, target_location, role_hint)
    """
    try:
        from proxy_runner.config import load_chain_config
    except ImportError:
        from ...proxy_runner.config import load_chain_config

    cfg = load_chain_config(chain_path)
    backend = cfg.get("backend", "socket")
    channels_def = cfg.get("channels", {})
    global_cfg = cfg.get("config", {})

    # Collect referenced channel names and handler roles
    in_producers: dict[str, list[str]] = {}
    in_consumers: dict[str, list[str]] = {}

    for h in cfg.get("handlers", []):
        h_name = h.get("name", h.get("type", "handler"))
        out_chs = h.get("output_channels") or h.get("output_channel") or []
        if isinstance(out_chs, str):
            out_chs = [out_chs]
        for ch in out_chs:
            in_producers.setdefault(str(ch), []).append(h_name)

        inp_chs = h.get("input_channels") or h.get("input_channel") or []
        if isinstance(inp_chs, str):
            inp_chs = [inp_chs]
        for ch in inp_chs:
            in_consumers.setdefault(str(ch), []).append(h_name)

    all_channel_names = sorted(set(channels_def.keys()) | set(in_producers.keys()) | set(in_consumers.keys()))
    results: list[tuple[str, str, str, str]] = []

    for ch in all_channel_names:
        ch_def = channels_def.get(ch, {})
        target = ""
        if backend == "shm":
            target = ch_def.get("path", f"/tmp/proxy_shm_{ch}.dat")
        elif backend == "file":
            target = ch_def.get("path", f"/tmp/proxy_file_{ch}")
        elif backend == "uds":
            target = ch_def.get("path", f"/tmp/proxy_uds_{ch}.sock")
        elif backend == "socket":
            port = ch_def.get("port") or global_cfg.get(f"channel.{ch}.port", 9001)
            host = ch_def.get("host") or global_cfg.get(f"channel.{ch}.host", "127.0.0.1")
            target = f"{host}:{port}"
        else:
            target = ch_def.get("path", ch)

        prods = in_producers.get(ch, [])
        cons = in_consumers.get(ch, [])
        prod_str = ", ".join(prods) if prods else "external"
        cons_str = ", ".join(cons) if cons else "egress"
        role_hint = f"{prod_str} -> {cons_str}"

        results.append((ch, backend, str(target), role_hint))

    return results


def _prompt_interactive_selection(options: list[tuple[str, str, str, str]], chain_name: str) -> Optional[tuple[str, str, str]]:
    """Prompt user with an interactive terminal selector or numbered list."""
    if sys.stdin.isatty():
        try:
            import curses

            def _curses_menu(stdscr):
                curses.curs_set(0)
                curses.use_default_colors()
                idx = 0
                while True:
                    stdscr.clear()
                    stdscr.addstr(0, 0, f"=== Proxy Channel Inspector - {chain_name} ===", curses.A_BOLD)
                    stdscr.addstr(1, 0, "Select a channel to snoop (UP/DOWN or j/k to navigate, ENTER to select, q to exit):\n")

                    for i, (ch_name, b_end, target, role) in enumerate(options):
                        line_text = f"  [{b_end:<6}] {ch_name:<20} -> {target:<32} ({role})"
                        if i == idx:
                            stdscr.addstr(3 + i, 0, f"> {line_text}", curses.A_REVERSE | curses.A_BOLD)
                        else:
                            stdscr.addstr(3 + i, 0, f"  {line_text}")

                    stdscr.refresh()
                    key = stdscr.getch()
                    if key in (curses.KEY_UP, ord("k"), ord("K")):
                        idx = (idx - 1) % len(options)
                    elif key in (curses.KEY_DOWN, ord("j"), ord("J")):
                        idx = (idx + 1) % len(options)
                    elif key in (10, 13, curses.KEY_ENTER):
                        return options[idx]
                    elif key in (ord("q"), ord("Q"), 27):
                        return None

            selected = curses.wrapper(_curses_menu)
            if selected:
                return selected[0], selected[1], selected[2]
            return None
        except Exception:
            pass

    # Fallback to plain numbered prompt
    print(colorize(f"\nDetected channels in {chain_name}:", Colors.BOLD))
    for i, (ch_name, b_end, target, role) in enumerate(options, 1):
        print(f"  {colorize(f'[{i}]', Colors.CYAN)} {ch_name:<18} [{b_end}] -> {target} ({role})")

    try:
        choice = input(colorize("\nEnter channel number to inspect (or press Enter for [1], 'q' to cancel): ", Colors.BOLD)).strip()
        if choice.lower() == "q":
            return None
        if not choice:
            selected = options[0]
        else:
            sel_idx = int(choice) - 1
            if 0 <= sel_idx < len(options):
                selected = options[sel_idx]
            else:
                warn("Invalid choice, defaulting to first channel.")
                selected = options[0]
        return selected[0], selected[1], selected[2]
    except Exception:
        return None


def run_inspect(args: argparse.Namespace) -> int:
    channel_arg = args.channel
    chain_arg = args.chain
    backend = args.backend
    fmt = args.format
    count = args.count

    # 1. Automatic resolution if no channel target is given or if given a TOML file
    target_channel = channel_arg
    chain_path: Optional[Path] = None

    if chain_arg:
        p = Path(chain_arg)
        if p.is_file():
            chain_path = p
        else:
            error(f"Specified chain configuration not found: {chain_arg}")
            return 1
    elif channel_arg and (channel_arg.endswith(".toml") or Path(channel_arg).is_file()):
        p = Path(channel_arg)
        if p.suffix == ".toml" and p.is_file():
            chain_path = p
            target_channel = None

    if not chain_path:
        # Check if the active running chain in Studio or on system can resolve this
        chain_path = _discover_running_chain()

    # 2. If chain is resolved, auto-detect channels and backend
    if chain_path:
        channels_info = _resolve_chain_channels(chain_path)
        if not channels_info:
            error(f"No channels defined or referenced in chain '{chain_path.name}'.")
            return 1

        if not target_channel or args.interactive:
            # Interactive menu to select which channel to inspect
            selected = _prompt_interactive_selection(channels_info, chain_path.name)
            if not selected:
                info("Inspection cancelled.")
                return 0
            ch_name, auto_backend, auto_target = selected
            target = auto_target
            backend = backend or auto_backend
            info(f"Auto-selected channel '{ch_name}' ({target}) [backend: {backend}]")
        else:
            # Match target_channel against channel names
            matched = next((item for item in channels_info if item[0] == target_channel), None)
            if matched:
                target = matched[2]
                backend = backend or matched[1]
            else:
                target = target_channel
                backend = backend or channels_info[0][1]
    else:
        if not target_channel:
            error("No channel target or active chain detected. Specify a channel, path, or run with --chain.")
            return 1
        target = target_channel
        backend = backend or "socket"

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

    elif backend == "shm":
        path = Path(target)
        if not path.is_file():
            error(f"Shared memory file does not exist: {path}")
            return 1

        try:
            fd = os.open(str(path), os.O_RDONLY)
            mm = mmap.mmap(fd, 0, access=mmap.ACCESS_READ)
        except Exception as ex:
            error(f"Failed to open shared memory file '{path}': {ex}")
            return 1

        try:
            if mm.size() < 64:
                error(f"Shared memory file '{path}' is too small to contain a valid header.")
                return 1

            magic, version, capacity, slot_payload_size = struct.unpack_from("<IIII", mm, 0)
            if magic != 0x50525859:  # 'PRXY'
                error(f"Invalid shared memory magic in '{path}': expected 0x50525859, found 0x{magic:08X}")
                return 1

            slot_size = 2048
            header_size = mm.size() - (capacity * slot_size)
            if header_size <= 0:
                header_size = 576

            # Start snooping from the current writeIndex
            current_write_idx = struct.unpack_from("<Q", mm, 64)[0]
            read_pos = current_write_idx

            info(
                f"Snooping shared memory ring buffer at {path} [capacity: {capacity}, writeIndex: {read_pos}]... (Ctrl+C to stop)"
            )

            mask = capacity - 1
            while True:
                write_idx = struct.unpack_from("<Q", mm, 64)[0]
                if read_pos < write_idx:
                    # Catch up if producer has lapped us
                    if write_idx - read_pos > capacity:
                        read_pos = write_idx - capacity

                    while read_pos < write_idx:
                        slot_offset = header_size + ((read_pos & mask) * slot_size)
                        seq = struct.unpack_from("<Q", mm, slot_offset)[0]
                        diff = seq - (read_pos + 1)
                        if diff >= 0:
                            # Slot write committed
                            length = struct.unpack_from("<I", mm, slot_offset + 8)[0]
                            if length <= slot_payload_size:
                                payload = bytes(mm[slot_offset + 12 : slot_offset + 12 + length])
                                captured += 1
                                _print_message(payload, fmt, captured)
                                if count and captured >= count:
                                    return 0
                        read_pos += 1
                else:
                    time.sleep(0.01)

        except KeyboardInterrupt:
            print()
            info(f"Stopped inspection. Captured {captured} message(s).")
            return 0
        finally:
            try:
                mm.close()
                os.close(fd)
            except Exception:
                pass
        return 0

    else:
        error(f"Backend '{backend}' inspection is not yet implemented.")
        return 1
