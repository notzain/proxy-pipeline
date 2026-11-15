"""
Backend trace capability contracts for proxy pipelines.

Defines the execution, tracing, and replay capabilities supported by each transport backend:
  - 'sim': Deterministic discrete step-wise simulation, golden trace assertions, and PCAP replay.
  - 'shm', 'socket', 'file', 'uds': High-throughput live transports supporting asynchronous execution,
    wiretap inspection, and real-time StatsD telemetry.
"""

from __future__ import annotations
from dataclasses import dataclass
from enum import Enum
from typing import Optional


class BackendTraceCapability(Enum):
    """Execution and verification capabilities of a transport backend."""

    DETERMINISTIC_REPLAY = "deterministic_replay"
    """Supports deterministic lock-step stepping, PCAP injection, and golden trace assertions."""

    LIVE_TELEMETRY_ONLY = "live_telemetry_only"
    """High-throughput live transport supporting real-time wiretap and telemetry, but nondeterministic."""


@dataclass(frozen=True)
class BackendCapabilityContract:
    """Declared capability contract for a transport backend."""

    backend: str
    trace_capability: BackendTraceCapability
    supports_pcap_replay: bool
    supports_trace_assertions: bool
    supports_wiretap: bool
    description: str


_BACKEND_CONTRACTS: dict[str, BackendCapabilityContract] = {
    "sim": BackendCapabilityContract(
        backend="sim",
        trace_capability=BackendTraceCapability.DETERMINISTIC_REPLAY,
        supports_pcap_replay=True,
        supports_trace_assertions=True,
        supports_wiretap=False,
        description="Deterministic discrete-event simulation backend with lock-step coordinator and trace assertions.",
    ),
    "shm": BackendCapabilityContract(
        backend="shm",
        trace_capability=BackendTraceCapability.LIVE_TELEMETRY_ONLY,
        supports_pcap_replay=False,
        supports_trace_assertions=False,
        supports_wiretap=True,
        description="Shared memory lockless SPSC queue transport for high-throughput zero-copy IPC.",
    ),
    "file": BackendCapabilityContract(
        backend="file",
        trace_capability=BackendTraceCapability.LIVE_TELEMETRY_ONLY,
        supports_pcap_replay=False,
        supports_trace_assertions=False,
        supports_wiretap=True,
        description="Filesystem-based atomic staging and directory watcher transport.",
    ),
    "socket": BackendCapabilityContract(
        backend="socket",
        trace_capability=BackendTraceCapability.LIVE_TELEMETRY_ONLY,
        supports_pcap_replay=False,
        supports_trace_assertions=False,
        supports_wiretap=False,
        description="Network UDP/IP socket transport for inter-node network communication.",
    ),
    "uds": BackendCapabilityContract(
        backend="uds",
        trace_capability=BackendTraceCapability.LIVE_TELEMETRY_ONLY,
        supports_pcap_replay=False,
        supports_trace_assertions=False,
        supports_wiretap=False,
        description="UNIX domain datagram socket transport for local process communication.",
    ),
}


def get_backend_capability_contract(backend: str) -> BackendCapabilityContract:
    """Returns the capability contract for the specified backend, defaulting to LIVE_TELEMETRY_ONLY for unknown backends."""
    normalized = backend.lower().strip()
    if normalized in _BACKEND_CONTRACTS:
        return _BACKEND_CONTRACTS[normalized]
    return BackendCapabilityContract(
        backend=normalized,
        trace_capability=BackendTraceCapability.LIVE_TELEMETRY_ONLY,
        supports_pcap_replay=False,
        supports_trace_assertions=False,
        supports_wiretap=False,
        description=f"Custom transport backend '{normalized}' (live telemetry only).",
    )


def validate_trace_capability(backend: str, require_deterministic: bool = False) -> Optional[str]:
    """
    Validates whether the backend supports deterministic trace assertions or PCAP replay.
    Returns an error message string if invalid, or None if valid.
    """
    contract = get_backend_capability_contract(backend)
    if require_deterministic and contract.trace_capability != BackendTraceCapability.DETERMINISTIC_REPLAY:
        return (
            f"Backend '{backend}' declares capability '{contract.trace_capability.value}', "
            f"which does not support deterministic trace assertions or step-by-step PCAP replay.\n"
            f"Trace assertions require a deterministic backend contract (e.g. '--backend sim')."
        )
    return None
