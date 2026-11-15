from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

from proxy_runner.contracts import (
    BackendCapabilityContract,
    BackendTraceCapability,
    get_backend_capability_contract,
    validate_trace_capability,
)


class BackendContractsTests(unittest.TestCase):
    def test_sim_backend_supports_deterministic_tracing_and_pcap(self):
        contract = get_backend_capability_contract("sim")
        self.assertEqual(contract.backend, "sim")
        self.assertEqual(contract.trace_capability, BackendTraceCapability.DETERMINISTIC_REPLAY)
        self.assertTrue(contract.supports_pcap_replay)
        self.assertTrue(contract.supports_trace_assertions)
        self.assertFalse(contract.supports_wiretap)

        err = validate_trace_capability("sim", require_deterministic=True)
        self.assertIsNone(err)

    def test_live_backends_declare_live_telemetry_only(self):
        for backend in ["shm", "socket", "file", "uds"]:
            contract = get_backend_capability_contract(backend)
            self.assertEqual(contract.backend, backend)
            self.assertEqual(contract.trace_capability, BackendTraceCapability.LIVE_TELEMETRY_ONLY)
            self.assertFalse(contract.supports_pcap_replay)
            self.assertFalse(contract.supports_trace_assertions)

            err = validate_trace_capability(backend, require_deterministic=True)
            self.assertIsNotNone(err)
            self.assertIn("live_telemetry_only", err)
            self.assertIn("--backend sim", err)

    def test_unknown_backend_defaults_to_live_telemetry_only(self):
        contract = get_backend_capability_contract("custom_transport")
        self.assertEqual(contract.backend, "custom_transport")
        self.assertEqual(contract.trace_capability, BackendTraceCapability.LIVE_TELEMETRY_ONLY)
        self.assertFalse(contract.supports_trace_assertions)


if __name__ == "__main__":
    unittest.main()
