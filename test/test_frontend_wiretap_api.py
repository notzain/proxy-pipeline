"""Integration tests for Studio wiretap API endpoints in tools/studio/frontend_runner.py."""

import json
from pathlib import Path
import tempfile
import time
import unittest
from urllib.request import Request, urlopen

from tools.proxy_runner.wiretap import ChannelWiretapManager
from tools.studio.frontend_runner import ChainProcessManager, FrontendStudioHandler
from tools.telemetry.collector import TelemetryCollector


class TestWiretapApi(unittest.TestCase):
    def setUp(self):
        self.mgr = ChannelWiretapManager()

    def test_unsupported_backend_snapshot(self):
        res = self.mgr.read_snapshot("socket", "127.0.0.1:9001")
        self.assertFalse(res["supported"])
        self.assertEqual(res["backend"], "socket")
        self.assertIn("SO_REUSEPORT", res["reason"])
        self.assertEqual(res["messages"], [])

    def test_file_backend_snapshot(self):
        with tempfile.TemporaryDirectory() as tmpdir:
            ch_dir = Path(tmpdir) / "orders"
            ch_dir.mkdir()
            (ch_dir / "msg1.dat").write_bytes(b'{"order": 1}')
            (ch_dir / "msg2.dat").write_bytes(b'{"order": 2}')

            res = self.mgr.read_snapshot("file", ch_dir, count=5)
            self.assertTrue(res["supported"])
            self.assertEqual(res["backend"], "file")
            self.assertEqual(len(res["messages"]), 2)
            self.assertEqual(res["messages"][0]["payload_json"], {"order": 1})
            self.assertEqual(res["messages"][1]["payload_json"], {"order": 2})


if __name__ == "__main__":
    unittest.main()
