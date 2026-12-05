"""Unit tests for tools/proxy_runner/wiretap.py."""

import json
import mmap
import os
from pathlib import Path
import struct
import tempfile
import time
import unittest
import zlib

from tools.proxy_runner.wiretap import (
    ChannelWiretapManager,
    FileWiretap,
    ShmWiretap,
    decode_message,
    format_hex,
)
from tools.proxyctl.core.envelope import pack_envelope


class TestWiretap(unittest.TestCase):
    def test_format_hex(self):
        data = b"Hello, World!"
        formatted = format_hex(data)
        self.assertIn("48 65 6c 6c 6f", formatted)
        self.assertIn("|Hello, World!|", formatted)

    def test_decode_raw_message(self):
        raw = b'{"order_id": 1234, "action": "BUY"}'
        decoded = decode_message(raw, index=5)
        self.assertEqual(decoded["index"], 5)
        self.assertEqual(decoded["size"], len(raw))
        self.assertFalse(decoded["is_envelope"])
        self.assertEqual(decoded["payload_json"], {"order_id": 1234, "action": "BUY"})
        self.assertIn("BUY", decoded["payload_text"])

    def test_decode_envelope_message(self):
        payload = b'{"symbol": "AAPL", "qty": 100}'
        env_bytes = pack_envelope(
            payload,
            version=1,
            protocol=1,
            timestamp_ns=1700000000000,
        )
        decoded = decode_message(env_bytes, index=1)
        self.assertTrue(decoded["is_envelope"])
        self.assertIsNotNone(decoded["envelope"])
        self.assertEqual(decoded["envelope"]["version"], 1)
        self.assertEqual(decoded["envelope"]["protocol"], 1)
        self.assertEqual(decoded["payload_json"], {"symbol": "AAPL", "qty": 100})

    def test_file_wiretap(self):
        with tempfile.TemporaryDirectory() as tmpdir:
            ch_dir = Path(tmpdir) / "orders"
            ch_dir.mkdir()
            wiretap = FileWiretap(ch_dir)

            # Initially empty
            self.assertEqual(wiretap.read_available(), [])

            # Write a file
            p1 = ch_dir / "msg_001.dat"
            p1.write_bytes(b"First message")

            msgs = wiretap.read_available()
            self.assertEqual(len(msgs), 1)
            self.assertEqual(msgs[0]["payload_text"], "First message")

            # Subsequent read without new files returns empty
            self.assertEqual(wiretap.read_available(), [])

            # Write a second file
            p2 = ch_dir / "msg_002.dat"
            p2.write_bytes(b"Second message")
            msgs2 = wiretap.read_available()
            self.assertEqual(len(msgs2), 1)
            self.assertEqual(msgs2[0]["payload_text"], "Second message")

    def test_file_wiretap_pxsg_batch_segment(self):
        with tempfile.TemporaryDirectory() as tmpdir:
            ch_dir = Path(tmpdir) / "batch_orders"
            ch_dir.mkdir()
            wiretap = FileWiretap(ch_dir)

            f1 = pack_envelope(b"frame-one", version=1, protocol=1, timestamp_ns=100)
            f2 = b"raw-frame-two"
            seg_bytes = b"PXSG" + struct.pack("<II", 1, 2) + struct.pack("<I", len(f1)) + f1 + struct.pack("<I", len(f2)) + f2
            (ch_dir / "seg_001.seg").write_bytes(seg_bytes)

            msgs = wiretap.read_available()
            self.assertEqual(len(msgs), 2)
            self.assertTrue(msgs[0]["is_envelope"])
            self.assertEqual(msgs[0]["payload_text"], "frame-one")
            self.assertFalse(msgs[1]["is_envelope"])
            self.assertEqual(msgs[1]["payload_text"], "raw-frame-two")

    def test_file_wiretap_pxlg_log_tailing_and_seal(self):
        with tempfile.TemporaryDirectory() as tmpdir:
            ch_dir = Path(tmpdir) / "log_orders"
            ch_dir.mkdir()
            (ch_dir / "cursors").mkdir()
            (ch_dir / "cursors" / "consumer_a.cur").write_bytes(b"PXCR" + b"\x00" * 24)

            wiretap = FileWiretap(ch_dir)
            seg_path = ch_dir / "log_0000000000000001.seg"

            def pack_record(payload: bytes) -> bytes:
                return struct.pack("<II", len(payload), zlib.crc32(payload) & 0xFFFFFFFF) + payload

            f1 = pack_envelope(b"log-one", version=1, protocol=1, timestamp_ns=100)
            seg_path.write_bytes(b"PXLG" + struct.pack("<II", 1, 0) + pack_record(f1))

            msgs1 = wiretap.read_available()
            self.assertEqual(len(msgs1), 1)
            self.assertTrue(msgs1[0]["is_envelope"])
            self.assertEqual(msgs1[0]["payload_text"], "log-one")
            self.assertEqual(msgs1[0]["transport"]["magic"], "PXLG")
            self.assertEqual(msgs1[0]["transport"]["offset"], 12)
            self.assertEqual(msgs1[0]["transport"]["segment"], "log_0000000000000001.seg")
            self.assertTrue(msgs1[0]["transport"]["crc32"].startswith("0x"))
            self.assertEqual(wiretap.read_available(), [])

            # Append a second record + seal sentinel to the same segment; wiretap must tail it.
            with open(seg_path, "ab") as fh:
                fh.write(pack_record(b"log-two"))
                fh.write(struct.pack("<II", 0xFFFFFFFF, 0))

            msgs2 = wiretap.read_available()
            self.assertEqual(len(msgs2), 1)
            self.assertEqual(msgs2[0]["payload_text"], "log-two")
            self.assertIn(seg_path, wiretap.seen_files)

            # Wiretap must never create cursor files in cursors/.
            self.assertEqual(
                [p.name for p in (ch_dir / "cursors").iterdir()],
                ["consumer_a.cur"],
            )

    def test_shm_wiretap_non_destructive(self):
        with tempfile.NamedTemporaryFile(delete=False) as f:
            shm_path = Path(f.name)

        try:
            capacity = 4
            slot_size = 2048
            slot_payload = 1024
            header_size = 576
            total_size = header_size + (capacity * slot_size)

            # Create SHM layout
            with open(shm_path, "wb") as f:
                f.write(b"\x00" * total_size)

            fd = os.open(str(shm_path), os.O_RDWR)
            mm = mmap.mmap(fd, 0, access=mmap.ACCESS_WRITE)

            # Write Header
            magic = 0x50525859
            version = 1
            struct.pack_into("<IIII", mm, 0, magic, version, capacity, slot_payload)
            # writeIndex = 0 at offset 64
            struct.pack_into("<Q", mm, 64, 0)
            # readIndex = 0 at offset 72
            struct.pack_into("<Q", mm, 72, 0)

            # Open snooper
            snooper = ShmWiretap(shm_path)
            self.assertTrue(snooper.open())
            self.assertEqual(snooper.read_available(), [])

            # Producer writes 1 slot
            payload_data = b"SHM Order Payload"
            slot_idx = 0
            slot_offset = header_size + (slot_idx * slot_size)
            seq = 1  # seq = writeIndex + 1
            length = len(payload_data)
            struct.pack_into("<Q", mm, slot_offset, seq)
            struct.pack_into("<I", mm, slot_offset + 8, length)
            struct.pack_into("<I", mm, slot_offset + 12, 0)  # flags = FlagInline
            mm[slot_offset + 16 : slot_offset + 16 + length] = payload_data

            # Increment writeIndex
            struct.pack_into("<Q", mm, 64, 1)

            # Snooper reads message
            msgs = snooper.read_available()
            self.assertEqual(len(msgs), 1)
            self.assertEqual(msgs[0]["payload_text"], "SHM Order Payload")

            # Ensure readIndex was NOT modified by snooper (non-destructive)
            read_idx = struct.unpack_from("<Q", mm, 72)[0]
            self.assertEqual(read_idx, 0)

            snooper.close()
            mm.close()
            os.close(fd)
        finally:
            if shm_path.exists():
                shm_path.unlink()

    def test_shm_wiretap_v6_with_slab_tail(self):
        with tempfile.NamedTemporaryFile(delete=False) as f:
            shm_path = Path(f.name)

        try:
            capacity = 4
            slot_size = 2048
            slot_payload = 1976
            header_size = 512
            slab_tail = 4096  # Simulates slab allocator metadata + blocks after slots
            total_size = header_size + (capacity * slot_size) + slab_tail

            with open(shm_path, "wb") as f:
                f.write(b"\x00" * total_size)

            fd = os.open(str(shm_path), os.O_RDWR)
            mm = mmap.mmap(fd, 0, access=mmap.ACCESS_WRITE)

            struct.pack_into("<IIII", mm, 0, 0x50525859, 6, capacity, slot_payload)
            struct.pack_into("<Q", mm, 64, 1)  # writeIndex = 1
            payload_data = b"SHM v6 Payload"
            struct.pack_into("<QII", mm, header_size, 1, len(payload_data), 0)
            mm[header_size + 16 : header_size + 16 + len(payload_data)] = payload_data

            snooper = ShmWiretap(shm_path, from_beginning=True)
            self.assertTrue(snooper.open())
            self.assertEqual(snooper.header_size, 512)
            msgs = snooper.read_available()
            self.assertEqual(len(msgs), 1)
            self.assertEqual(msgs[0]["payload_text"], "SHM v6 Payload")
            self.assertEqual(msgs[0]["transport"]["backend"], "shm")
            self.assertEqual(msgs[0]["transport"]["version"], 6)
            self.assertEqual(msgs[0]["transport"]["storage"], "inline")
            self.assertEqual(msgs[0]["transport"]["slot_index"], 0)

            snooper.close()
            mm.close()
            os.close(fd)
        finally:
            if shm_path.exists():
                shm_path.unlink()

    def test_channel_wiretap_manager_unsupported_backends(self):
        mgr = ChannelWiretapManager()
        supported, reason = mgr.get_channel_support("socket")
        self.assertFalse(supported)
        self.assertIn("SO_REUSEPORT", reason)

        supported_uds, reason_uds = mgr.get_channel_support("uds")
        self.assertFalse(supported_uds)
        self.assertIn("point-to-point", reason_uds)

        supported_shm, _ = mgr.get_channel_support("shm")
        self.assertTrue(supported_shm)


if __name__ == "__main__":
    unittest.main()
