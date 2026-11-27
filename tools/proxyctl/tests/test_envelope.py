import struct
import unittest

from tools.proxyctl.core.envelope import ENVELOPE_MAGIC, unpack_envelope


class TestEnvelope(unittest.TestCase):
    def test_unpack_valid_envelope(self):
        payload = b'{"msg": "hello proxy"}'
        timestamp_ns = 1700000000123456789
        # Pack V1 header: uint16 magic, uint8 version, uint8 protocol, uint16 meta_len, uint64 payload_len, uint64 timestamp_ns
        header = struct.pack("<HBBHQQ", ENVELOPE_MAGIC, 1, 0, 0, len(payload), timestamp_ns)
        packet = header + payload

        env = unpack_envelope(packet)
        self.assertIsNotNone(env)
        self.assertTrue(env.is_valid_magic)
        self.assertEqual(env.magic, ENVELOPE_MAGIC)
        self.assertEqual(env.version, 1)
        self.assertEqual(env.protocol, 0)
        self.assertEqual(env.metadata_length, 0)
        self.assertEqual(env.payload_length, len(payload))
        self.assertEqual(env.timestamp_ns, timestamp_ns)
        self.assertEqual(env.payload, payload)

    def test_unpack_too_short(self):
        self.assertIsNone(unpack_envelope(b"short"))


if __name__ == "__main__":
    unittest.main()
