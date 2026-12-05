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
import zlib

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


def decode_message(
    msg_bytes: bytes,
    index: int = 1,
    skipped_before: int = 0,
    transport: Optional[dict[str, Any]] = None,
) -> dict[str, Any]:
    """Decode raw message bytes into standard inspection envelope dictionary.

    Returns structured dict with payload_text, json (if valid), envelope metadata,
    optional backend transport header metadata, raw bytes list, formatted hexdump,
    sequence index, and skipped message count.
    """
    length = len(msg_bytes)
    result: dict[str, Any] = {
        "index": index,
        "skipped_before": skipped_before,
        "size": length,
        "raw_bytes": list(msg_bytes),
        "timestamp_ns": time.time_ns(),
        "transport": transport,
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
    SHM_V6_HEADER_SIZE = 512
    SLOT_SIZE = 2048
    _STORAGE_NAMES = {
        0: "inline",
        1: "indirect",
        2: "staged_file",
        3: "abandoned",
    }

    def __init__(self, path: Path | str, from_beginning: bool = False):
        self.path = Path(path)
        self.from_beginning = from_beginning
        self._fd: Optional[int] = None
        self._mm: Optional[mmap.mmap] = None
        self._inode: Optional[int] = None
        self.version = 0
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
            self._inode = os.fstat(self._fd).st_ino
            self._mm = mmap.mmap(self._fd, 0, access=mmap.ACCESS_READ)
            if self._mm.size() < 64:
                self.close()
                return False

            magic, version, capacity, slot_payload_size = struct.unpack_from("<IIII", self._mm, 0)
            if magic != self.SHM_MAGIC or capacity == 0:
                self.close()
                return False

            self.version = version
            self.capacity = capacity
            self.slot_payload_size = slot_payload_size
            if version >= 6:
                # ShmHeader v6 is strictly 512 bytes; slab allocator metadata & blocks follow the slot array.
                self.header_size = self.SHM_V6_HEADER_SIZE
            else:
                self.header_size = self._mm.size() - (self.capacity * self.SLOT_SIZE)
                if self.header_size <= 0:
                    self.header_size = 576

            if self.header_size + (self.capacity * self.SLOT_SIZE) > self._mm.size():
                self.close()
                return False

            current_write_idx = struct.unpack_from("<Q", self._mm, 64)[0]
            if self.from_beginning:
                self.read_pos = max(0, current_write_idx - self.capacity)
            else:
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
        self._inode = None

    def read_available(self, max_messages: int = 50) -> list[dict[str, Any]]:
        """Read newly committed messages up to max_messages without blocking."""
        if self._mm is not None and self._inode is not None:
            try:
                if os.stat(self.path).st_ino != self._inode:
                    # Backing SHM file was unlinked and recreated by a new chain run.
                    self.close()
                    self.from_beginning = True
            except OSError:
                self.close()
                return []

        if not self._mm:
            if not self.open():
                return []

        assert self._mm is not None
        messages = []
        try:
            write_idx = struct.unpack_from("<Q", self._mm, 64)[0]
            if write_idx < self.read_pos:
                # Ring buffer was re-initialized in place by a restarted chain.
                self.read_pos = max(0, write_idx - self.capacity)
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
                        length, flags = struct.unpack_from("<II", self._mm, slot_offset + 8)
                        if length <= self.slot_payload_size:
                            payload = bytes(self._mm[slot_offset + 16 : slot_offset + 16 + length])
                            # Use absolute monotonic sequence number as message index
                            msg_index = int(self.read_pos + 1)
                            transport = {
                                "backend": "shm",
                                "magic": "PRXY",
                                "version": self.version,
                                "slot_index": int(self.read_pos & mask),
                                "sequence": int(seq),
                                "storage": self._STORAGE_NAMES.get(flags & 0xFF, f"unknown({flags & 0xFF})"),
                                "payload_format": "raw" if (flags & (1 << 8)) else "enveloped",
                                "flags": f"0x{flags:04X}",
                                "write_index": int(write_idx),
                            }
                            messages.append(
                                decode_message(payload, index=msg_index, skipped_before=skipped, transport=transport)
                            )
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


_PXLG_MAGIC = b"PXLG"
_PXLG_HEADER_SIZE = 12
_PXLG_RECORD_HEADER_SIZE = 8
_PXLG_SEAL_SENTINEL = 0xFFFFFFFF


def _is_pxlg_file(path: Path) -> bool:
    """Return True if *path* begins with a valid PXLG v1 log segment header."""
    try:
        with open(path, "rb") as fh:
            hdr = fh.read(_PXLG_HEADER_SIZE)
        if len(hdr) < _PXLG_HEADER_SIZE or hdr[:4] != _PXLG_MAGIC:
            return False
        (version,) = struct.unpack_from("<I", hdr, 4)
        return version == 1
    except OSError:
        return False


def _read_pxlg_records(path: Path, offset: int, max_records: int) -> tuple[list[tuple[bytes, int, int]], int, bool]:
    """Read up to *max_records* complete CRC-validated records from a PXLG log segment.

    Returns ``(records, new_offset, is_sealed)`` where each record is ``(payload, record_offset, crc32)``
    without modifying the file or any cursors.
    """
    records: list[tuple[bytes, int, int]] = []
    pos = max(offset, _PXLG_HEADER_SIZE)
    sealed = False

    with open(path, "rb") as fh:
        fh.seek(0, os.SEEK_END)
        file_size = fh.tell()
        if file_size < _PXLG_HEADER_SIZE:
            return records, pos, False

        fh.seek(pos)
        while len(records) < max_records and (file_size - pos) >= _PXLG_RECORD_HEADER_SIZE:
            rec_hdr = fh.read(_PXLG_RECORD_HEADER_SIZE)
            if len(rec_hdr) < _PXLG_RECORD_HEADER_SIZE:
                break
            length, expected_crc = struct.unpack("<II", rec_hdr)
            if length == _PXLG_SEAL_SENTINEL:
                pos += _PXLG_RECORD_HEADER_SIZE
                sealed = True
                break
            if (file_size - (pos + _PXLG_RECORD_HEADER_SIZE)) < length:
                # Producer is mid-write or left a torn tail; wait without advancing pos.
                break
            payload = fh.read(length) if length > 0 else b""
            if len(payload) != length:
                break
            if (zlib.crc32(payload) & 0xFFFFFFFF) != expected_crc:
                break
            records.append((payload, pos, expected_crc))
            pos += _PXLG_RECORD_HEADER_SIZE + length

    return records, pos, sealed


class FileWiretap:
    """Non-destructive snooper for file-backend channels watching directory paths."""

    def __init__(self, path: Path | str):
        self.path = Path(path)
        self.seen_files: set[Path] = set()
        self._log_offsets: dict[Path, int] = {}
        self.message_index = 0

    def _decode_file_bytes(
        self,
        path: Path,
        data: bytes,
        max_messages: int,
        messages: list[dict[str, Any]],
    ) -> None:
        segment_frames = _unpack_pxsg_segment(data)
        if segment_frames is not None:
            total_frames = len(segment_frames)
            for frame_idx, frame_bytes in enumerate(segment_frames):
                if len(messages) >= max_messages:
                    break
                self.message_index += 1
                transport = {
                    "backend": "file",
                    "mode": "batch",
                    "magic": "PXSG",
                    "version": 1,
                    "file": path.name,
                    "frame_index": frame_idx,
                    "frame_count": total_frames,
                }
                messages.append(decode_message(frame_bytes, self.message_index, transport=transport))
            return

        if len(messages) < max_messages:
            self.message_index += 1
            transport = {
                "backend": "file",
                "mode": "file",
                "file": path.name,
            }
            messages.append(decode_message(data, self.message_index, transport=transport))

    def _tail_pxlg_file(self, path: Path, max_messages: int, messages: list[dict[str, Any]]) -> None:
        budget = max_messages - len(messages)
        if budget <= 0:
            return
        offset = self._log_offsets.get(path, _PXLG_HEADER_SIZE)
        records, new_offset, sealed = _read_pxlg_records(path, offset, budget)
        self._log_offsets[path] = new_offset
        for rec_bytes, rec_offset, rec_crc in records:
            self.message_index += 1
            transport = {
                "backend": "file",
                "mode": "log",
                "magic": "PXLG",
                "version": 1,
                "segment": path.name,
                "offset": rec_offset,
                "record_length": len(rec_bytes),
                "crc32": f"0x{rec_crc:08X}",
            }
            messages.append(decode_message(rec_bytes, self.message_index, transport=transport))
        if sealed:
            self._log_offsets.pop(path, None)
            self.seen_files.add(path)

    def read_available(self, max_messages: int = 50) -> list[dict[str, Any]]:
        """Read newly arrived files or newly appended PXLG log records in the channel directory."""
        if not self.path.exists():
            return []

        # Drop tracked offsets for segments reclaimed by consumers.
        for stale in [p for p in self._log_offsets if not p.exists()]:
            self._log_offsets.pop(stale, None)

        messages: list[dict[str, Any]] = []
        try:
            if self.path.is_file():
                if self.path in self._log_offsets or _is_pxlg_file(self.path):
                    self._tail_pxlg_file(self.path, max_messages, messages)
                else:
                    with open(self.path, "rb") as fh:
                        data = fh.read()
                    self._decode_file_bytes(self.path, data, max_messages, messages)
            elif self.path.is_dir():
                for f in sorted(self.path.glob("*")):
                    if f.name.startswith(".") or not f.is_file():
                        continue
                    if f in self.seen_files:
                        continue
                    if f in self._log_offsets or _is_pxlg_file(f):
                        self._tail_pxlg_file(f, max_messages, messages)
                    else:
                        self.seen_files.add(f)
                        with open(f, "rb") as fh:
                            data = fh.read()
                        self._decode_file_bytes(f, data, max_messages, messages)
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
