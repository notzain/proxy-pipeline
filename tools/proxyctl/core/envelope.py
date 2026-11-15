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
    """Unpack a V1 18-byte packed EnvelopeHeader from bytes."""
    # V1 layout:
    # uint16 magic (2)
    # uint8  version (1)
    # uint8  protocol (1)
    # uint16 metadataLength (2)
    # uint32 payloadLength (4)
    # uint64 timestampNs (8)
    # Total = 18 bytes packed (little-endian or native struct layout)
    header_size = 18
    if len(data) < header_size:
        return None

    # Wire layout is little-endian packed (standard x86/ARM struct) or network endian
    # In C++ #pragma pack(push, 1):
    # struct EnvelopeHeader { uint16_t; uint8_t; uint8_t; uint16_t; uint32_t; uint64_t; }
    # Try little endian (<HBBIHQ)
    magic, version, protocol, meta_len, payload_len, timestamp_ns = struct.unpack_from("<HBBIHQ", data, 0)
    
    if magic != ENVELOPE_MAGIC:
        # Try big endian (>HBBIHQ)
        magic_be, version_be, protocol_be, meta_len_be, payload_len_be, timestamp_ns_be = struct.unpack_from(">HBBIHQ", data, 0)
        if magic_be == ENVELOPE_MAGIC:
            magic, version, protocol, meta_len, payload_len, timestamp_ns = (
                magic_be, version_be, protocol_be, meta_len_be, payload_len_be, timestamp_ns_be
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
    header = struct.pack("<HBBIHQ", ENVELOPE_MAGIC, version, protocol, meta_len, payload_len, timestamp_ns)
    return header + metadata + payload

