"""Binary EnvelopeHeader decoder for the Proxy wire protocol."""

from __future__ import annotations

from dataclasses import dataclass
from datetime import datetime, timezone
import struct


ENVELOPE_MAGIC = 0x5058  # 'PX'


@dataclass
class DecodedEnvelope:
    magic: int
    version: int
    protocol: int
    metadata_length: int
    payload_length: int
    timestamp_ns: int
    metadata: bytes
    payload: bytes

    @property
    def is_valid_magic(self) -> bool:
        return self.magic == ENVELOPE_MAGIC

    @property
    def timestamp_dt(self) -> datetime:
        return datetime.fromtimestamp(self.timestamp_ns / 1_000_000_000.0, tz=timezone.utc)


def unpack_envelope(data: bytes) -> DecodedEnvelope | None:
    """Unpack a 22-byte packed EnvelopeHeader from bytes."""
    # Layout:
    # uint16 magic (2)
    # uint8  version (1)
    # uint8  protocol (1)
    # uint16 metadataLength (2)
    # uint64 payloadLength (8)
    # uint64 timestampNs (8)
    # Total = 22 bytes packed
    header_size = 22
    if len(data) < header_size:
        return None

    # Proxy Wire Format v1 uses big-endian (>HBBHQQ); fall back to little-endian for legacy dumps.
    magic, version, protocol, meta_len, payload_len, timestamp_ns = struct.unpack_from(">HBBHQQ", data, 0)

    if magic != ENVELOPE_MAGIC:
        magic_le, version_le, protocol_le, meta_len_le, payload_len_le, timestamp_ns_le = struct.unpack_from(
            "<HBBHQQ", data, 0
        )
        if magic_le == ENVELOPE_MAGIC:
            magic, version, protocol, meta_len, payload_len, timestamp_ns = (
                magic_le,
                version_le,
                protocol_le,
                meta_len_le,
                payload_len_le,
                timestamp_ns_le,
            )

    meta_start = header_size
    meta_end = meta_start + meta_len
    payload_end = meta_end + payload_len

    metadata = data[meta_start:meta_end] if len(data) >= meta_end else b""
    payload = data[meta_end:payload_end] if len(data) >= payload_end else data[meta_end:]

    return DecodedEnvelope(
        magic=magic,
        version=version,
        protocol=protocol,
        metadata_length=meta_len,
        payload_length=payload_len,
        timestamp_ns=timestamp_ns,
        metadata=metadata,
        payload=payload,
    )


def pack_envelope(
    payload: bytes,
    version: int = 1,
    protocol: int = 1,
    timestamp_ns: int = 0,
    metadata: bytes = b"",
) -> bytes:
    """Pack an EnvelopeHeader followed by optional metadata and payload bytes."""
    meta_len = len(metadata)
    payload_len = len(payload)
    header = struct.pack(">HBBHQQ", ENVELOPE_MAGIC, version, protocol, meta_len, payload_len, timestamp_ns)
    return header + metadata + payload

