"""Zero-dependency wiretap and channel inspection engine.

Provides non-destructive message inspection across supported Proxy backends:
- SHM: Non-destructive memory-mapped ring buffer snooper (reads slots up to writeIndex without advancing readIndex).
- File: Non-destructive directory/file polling.
- Sim: Hold-socket and coordinator packet tap.

For network backends ('socket' UDP and 'uds'):
Direct socket re-binding causes kernel packet round-robining/theft from downstream handlers
or socket address collisions. Without external packet capture libraries or transport-level mirrors,
wiretap explicitly flags these as unsupported in zero-dependency mode.
"""

from __future__ import annotations

import json
import mmap
import os
from pathlib import Path
import struct
import time
from typing import Any, Generator, Optional

from tools.proxyctl.core.envelope import DecodedEnvelope, unpack_envelope


def format_hex(data: bytes) -> str:
    """Format bytes into standard 16-byte offset hex + ASCII dump with 8-byte gutter."""
    lines = []
    # Ruler header
    lines.append("OFFSET    00 01 02 03 04 05 06 07  08 09 0A 0B 0C 0D 0E 0F  |ASCII|")
    for i in range(0, len(data), 16):
        chunk = data[i : i + 16]
        part1 = " ".join(f"{b:02x}" for b in chunk[:8])
        part2 = " ".join(f"{b:02x}" for b in chunk[8:])
        hex_col = f"{part1:<23}  {part2:<23}"
        ascii_chars = "".join(chr(b) if 32 <= b < 127 else "." for b in chunk)
        lines.append(f"{i:08x}  {hex_col}  |{ascii_chars}|")
    return "\n".join(lines)


def decode_message(msg_bytes: bytes, index: int = 1, skipped_before: int = 0) -> dict[str, Any]:
    """Decode raw message bytes into standard inspection envelope dictionary.

    Returns structured dict with payload_text, json (if valid), envelope metadata,
    raw bytes list, formatted hexdump, sequence index, and skipped message count.
    """
    length = len(msg_bytes)
    result: dict[str, Any] = {
        "index": index,
        "skipped_before": skipped_before,
        "size": length,
        "raw_bytes": list(msg_bytes),
        "timestamp_ns": time.time_ns(),
        "is_envelope": False,
        "envelope": None,
        "payload_text": "",
        "payload_json": None,
        "hexdump": format_hex(msg_bytes),
    }

    env: Optional[DecodedEnvelope] = unpack_envelope(msg_bytes)
    if env and env.is_valid_magic:
        result["is_envelope"] = True
        result["envelope"] = {
            "magic": f"0x{env.magic:04X}",
            "version": env.version,
            "protocol": env.protocol,
            "timestamp_ns": env.timestamp_ns,
            "timestamp_iso": env.timestamp_dt.isoformat() if env.timestamp_dt else "",
            "metadata_length": env.metadata_length,
            "payload_length": env.payload_length,
        }
        payload_bytes = env.payload
    else:
        payload_bytes = msg_bytes

    try:
        text = payload_bytes.decode("utf-8")
        result["payload_text"] = text
        try:
            result["payload_json"] = json.loads(text)
        except Exception:
            result["payload_json"] = None
    except UnicodeDecodeError:
        result["payload_text"] = ""
        result["payload_json"] = None

    return result


class ShmWiretap:
    """Non-destructive snooper for Proxy shared memory ring buffers (/tmp/proxy_shm_*.dat).

    Opens the ring buffer with read-only access (mmap.ACCESS_READ).
    Reads committed slots up to writeIndex without advancing or writing to readIndex,
    ensuring zero impact on running producer and consumer handlers.
    """

    SHM_MAGIC = 0x50525859  # 'PRXY'
    SLOT_SIZE = 2048

    def __init__(self, path: Path | str):
        self.path = Path(path)
        self._fd: Optional[int] = None
        self._mm: Optional[mmap.mmap] = None
        self.capacity = 0
        self.slot_payload_size = 0
        self.header_size = 0
        self.read_pos = 0
        self.message_index = 0

    def open(self) -> bool:
        """Open and validate the shared memory file."""
        if not self.path.is_file():
            return False
        try:
            self._fd = os.open(str(self.path), os.O_RDONLY)
            self._mm = mmap.mmap(self._fd, 0, access=mmap.ACCESS_READ)
            if self._mm.size() < 64:
                self.close()
                return False

            magic, version, capacity, slot_payload_size = struct.unpack_from("<IIII", self._mm, 0)
            if magic != self.SHM_MAGIC:
                self.close()
                return False

            self.capacity = capacity
            self.slot_payload_size = slot_payload_size
            self.header_size = self._mm.size() - (self.capacity * self.SLOT_SIZE)
            if self.header_size <= 0:
                self.header_size = 576

            current_write_idx = struct.unpack_from("<Q", self._mm, 64)[0]
            self.read_pos = current_write_idx
            return True
        except Exception:
            self.close()
            return False

    def close(self) -> None:
        """Close memory map and file descriptor."""
        if self._mm:
            try:
                self._mm.close()
            except Exception:
                pass
            self._mm = None
        if self._fd is not None:
            try:
                os.close(self._fd)
            except Exception:
                pass
            self._fd = None

    def read_available(self, max_messages: int = 50) -> list[dict[str, Any]]:
        """Read newly committed messages up to max_messages without blocking."""
        if not self._mm:
            if not self.open():
                return []

        assert self._mm is not None
        messages = []
        try:
            write_idx = struct.unpack_from("<Q", self._mm, 64)[0]
            if self.read_pos < write_idx:
                skipped = 0
                if write_idx - self.read_pos > self.capacity:
                    skipped = (write_idx - self.capacity) - self.read_pos
                    self.read_pos = write_idx - self.capacity

                mask = self.capacity - 1
                while self.read_pos < write_idx and len(messages) < max_messages:
                    slot_offset = self.header_size + ((self.read_pos & mask) * self.SLOT_SIZE)
                    seq = struct.unpack_from("<Q", self._mm, slot_offset)[0]
                    diff = seq - (self.read_pos + 1)
                    if diff >= 0:
                        length = struct.unpack_from("<I", self._mm, slot_offset + 8)[0]
                        if length <= self.slot_payload_size:
                            payload = bytes(self._mm[slot_offset + 16 : slot_offset + 16 + length])
                            # Use absolute monotonic sequence number as message index
                            msg_index = int(self.read_pos + 1)
                            messages.append(decode_message(payload, index=msg_index, skipped_before=skipped))
                            skipped = 0
                    self.read_pos += 1
        except Exception:
            self.close()
        return messages


def _unpack_pxsg_segment(data: bytes) -> list[bytes] | None:
    """If *data* is a valid PXSG batch segment, return its slice payloads; else None."""
    if len(data) < 12 or data[:4] != b"PXSG":
        return None
    version, frame_count = struct.unpack_from("<II", data, 4)
    if version != 1 or frame_count > (len(data) - 12) // 4:
        return None

    frames: list[bytes] = []
    pos = 12
    for _ in range(frame_count):
        if len(data) - pos < 4:
            return None
        (frame_len,) = struct.unpack_from("<I", data, pos)
        pos += 4
        if len(data) - pos < frame_len:
            return None
        frames.append(data[pos : pos + frame_len])
        pos += frame_len

    if pos != len(data):
        return None
    return frames


class FileWiretap:
    """Non-destructive snooper for file-backend channels watching directory paths."""

    def __init__(self, path: Path | str):
        self.path = Path(path)
        self.seen_files: set[Path] = set()
        self.message_index = 0

    def _decode_file_bytes(self, data: bytes, max_messages: int, messages: list[dict[str, Any]]) -> None:
        segment_frames = _unpack_pxsg_segment(data)
        if segment_frames is not None:
            for frame_bytes in segment_frames:
                if len(messages) >= max_messages:
                    break
                self.message_index += 1
                messages.append(decode_message(frame_bytes, self.message_index))
            return

        if len(messages) < max_messages:
            self.message_index += 1
            messages.append(decode_message(data, self.message_index))

    def read_available(self, max_messages: int = 50) -> list[dict[str, Any]]:
        """Read newly arrived files in the channel directory."""
        if not self.path.exists():
            return []

        messages: list[dict[str, Any]] = []
        try:
            if self.path.is_file():
                with open(self.path, "rb") as fh:
                    data = fh.read()
                self._decode_file_bytes(data, max_messages, messages)
            elif self.path.is_dir():
                for f in sorted(self.path.glob("*")):
                    if f.name.startswith("."):
                        continue
                    if f.is_file() and f not in self.seen_files:
                        self.seen_files.add(f)
                        with open(f, "rb") as fh:
                            data = fh.read()
                        self._decode_file_bytes(data, max_messages, messages)
                        if len(messages) >= max_messages:
                            break
        except Exception:
            pass
        return messages


class ChannelWiretapManager:
    """Coordinates wiretap snooping across channels, transports, and rate limits."""

    SUPPORTED_BACKENDS = {"shm", "file", "sim"}
    UNSUPPORTED_REASONS = {
        "socket": "Direct UDP socket binding with SO_REUSEPORT causes kernel packet round-robining/theft from active handlers. Safe wiretapping requires a transport mirror or passive BPF packet capture.",
        "uds": "UNIX domain sockets are point-to-point and reject duplicate listeners (EADDRINUSE). Safe wiretapping requires a dedicated tap socket.",
    }

    def __init__(self):
        self.shm_snoopers: dict[str, ShmWiretap] = {}
        self.file_snoopers: dict[str, FileWiretap] = {}

    def get_channel_support(self, backend: str) -> tuple[bool, str]:
        """Check if backend is supported under zero-dependency wiretap."""
        if backend in self.SUPPORTED_BACKENDS:
            return True, "Supported"
        reason = self.UNSUPPORTED_REASONS.get(backend, f"Backend '{backend}' is not supported for wiretap.")
        return False, reason

    def get_shm_snooper(self, channel_path: Path | str) -> ShmWiretap:
        key = str(channel_path)
        if key not in self.shm_snoopers:
            self.shm_snoopers[key] = ShmWiretap(channel_path)
        return self.shm_snoopers[key]

    def get_file_snooper(self, channel_path: Path | str) -> FileWiretap:
        key = str(channel_path)
        if key not in self.file_snoopers:
            self.file_snoopers[key] = FileWiretap(channel_path)
        return self.file_snoopers[key]

    def read_snapshot(
        self,
        backend: str,
        target_path: Path | str,
        count: int = 10,
    ) -> dict[str, Any]:
        """Read a snapshot of recent messages from a channel."""
        supported, reason = self.get_channel_support(backend)
        if not supported:
            return {
                "supported": False,
                "backend": backend,
                "reason": reason,
                "messages": [],
            }

        messages: list[dict[str, Any]] = []
        if backend == "shm":
            snooper = self.get_shm_snooper(target_path)
            messages = snooper.read_available(max_messages=count)
        elif backend == "file":
            snooper = self.get_file_snooper(target_path)
            messages = snooper.read_available(max_messages=count)
        elif backend == "sim":
            # Handled via simulation coordinator
            pass

        return {
            "supported": True,
            "backend": backend,
            "target": str(target_path),
            "messages": messages,
        }
