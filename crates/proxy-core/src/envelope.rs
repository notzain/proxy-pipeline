use std::ops::Deref;
use thiserror::Error;
use zerocopy::{FromBytes, Immutable, IntoBytes, KnownLayout, NetworkEndian, U16, U64};

/// Binary envelope magic constant (0x5058 = 'PX').
pub const ENVELOPE_MAGIC: u16 = 0x5058;

/// Binary envelope protocol version.
pub const ENVELOPE_VERSION: u8 = 1;

/// Maximum total size of an enveloped frame accepted by ingress buffers.
pub const MAX_ENVELOPE_FRAME_BYTES: usize = 65535;

/// Packed binary header size in bytes.
pub const HEADER_SIZE: usize = std::mem::size_of::<EnvelopeHeader>();

/// Declares how the bytes of a received slot / task must be interpreted by the dispatcher.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PayloadFormat {
    /// Bytes are a native Proxy wire envelope and must be parsed via `EnvelopeView::try_from()`.
    Enveloped,
    /// Bytes are the bare application payload (no envelope header), e.g. leased zero-copy memory.
    Raw,
}

#[derive(Error, Debug, PartialEq, Eq)]
pub enum EnvelopeError {
    #[error("Buffer too small: got {actual} bytes, expected at least {HEADER_SIZE}")]
    BufferTooSmall { actual: usize },
    #[error("Frame too large: got {actual} bytes, max is {max}")]
    FrameTooLarge { actual: usize, max: usize },
    #[error("Invalid magic: expected 0x5058 ('PX'), got 0x{actual:04x}")]
    InvalidMagic { actual: u16 },
    #[error("Unsupported version: expected {expected}, got {actual}")]
    UnsupportedVersion { expected: u8, actual: u8 },
    #[error("Frame truncated: header indicates {expected} total bytes, buffer has {actual}")]
    FrameTruncated { expected: usize, actual: usize },
    #[error("Frame length mismatch: header indicates {expected} total bytes, buffer has {actual}")]
    TrailingBytes { expected: usize, actual: usize },
}

/// Fixed 22-byte packed binary envelope header (v1).
///
/// Guaranteed valid by construction when created with `new()` or `default()`.
/// Big-endian fields are safely represented using network-endian zero-cost primitives.
#[derive(FromBytes, IntoBytes, KnownLayout, Immutable, Clone, Copy, Debug, PartialEq, Eq)]
#[repr(C, packed)]
pub struct EnvelopeHeader {
    magic: U16<NetworkEndian>,
    version: u8,
    protocol: u8,
    metadata_length: U16<NetworkEndian>,
    payload_length: U64<NetworkEndian>,
    timestamp_ns: U64<NetworkEndian>,
}

const _: () = assert!(std::mem::size_of::<EnvelopeHeader>() == 22);

impl Default for EnvelopeHeader {
    fn default() -> Self {
        Self {
            magic: U16::new(ENVELOPE_MAGIC),
            version: ENVELOPE_VERSION,
            protocol: 0,
            metadata_length: U16::new(0),
            payload_length: U64::new(0),
            timestamp_ns: U64::new(0),
        }
    }
}

impl EnvelopeHeader {
    /// Constructs a guaranteed-valid envelope header.
    #[inline]
    pub fn new(protocol: u8, metadata_len: u16, payload_len: u64, timestamp_ns: u64) -> Self {
        Self {
            magic: U16::new(ENVELOPE_MAGIC),
            version: ENVELOPE_VERSION,
            protocol,
            metadata_length: U16::new(metadata_len),
            payload_length: U64::new(payload_len),
            timestamp_ns: U64::new(timestamp_ns),
        }
    }

    #[inline]
    pub fn magic(&self) -> u16 {
        self.magic.get()
    }

    #[inline]
    pub fn version(&self) -> u8 {
        self.version
    }

    #[inline]
    pub fn protocol(&self) -> u8 {
        self.protocol
    }

    #[inline]
    pub fn metadata_length(&self) -> usize {
        self.metadata_length.get() as usize
    }

    #[inline]
    pub fn payload_length(&self) -> usize {
        self.payload_length.get() as usize
    }

    #[inline]
    pub fn timestamp_ns(&self) -> u64 {
        self.timestamp_ns.get()
    }

    #[inline]
    pub fn total_frame_size(&self) -> usize {
        HEADER_SIZE + self.metadata_length() + self.payload_length()
    }
}

/// Zero-copy, non-owning view over a complete, validated envelope frame.
///
/// Implements `Deref<Target = [u8]>` to directly access the message payload slice.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct EnvelopeView<'a> {
    frame: &'a [u8],
    header: &'a EnvelopeHeader,
    metadata: &'a [u8],
    payload: &'a [u8],
}

impl<'a> EnvelopeView<'a> {
    /// Returns the complete wire frame (Header + Metadata + Payload).
    #[inline]
    pub fn frame(&self) -> &'a [u8] {
        self.frame
    }

    #[inline]
    pub fn header(&self) -> &'a EnvelopeHeader {
        self.header
    }

    #[inline]
    pub fn protocol(&self) -> u8 {
        self.header.protocol()
    }

    #[inline]
    pub fn timestamp_ns(&self) -> u64 {
        self.header.timestamp_ns()
    }

    #[inline]
    pub fn metadata(&self) -> &'a [u8] {
        self.metadata
    }

    #[inline]
    pub fn payload(&self) -> &'a [u8] {
        self.payload
    }
}

impl<'a> EnvelopeView<'a> {
    /// Parses an envelope from an unbounded out-of-band buffer (e.g. a staged SHM file)
    /// without enforcing `MAX_ENVELOPE_FRAME_BYTES`.
    pub fn parse_unbounded(buf: &'a [u8]) -> Result<Self, EnvelopeError> {
        Self::parse_inner(buf, false)
    }

    fn parse_inner(buf: &'a [u8], enforce_max_frame_bytes: bool) -> Result<Self, EnvelopeError> {
        let (header, rest) = EnvelopeHeader::ref_from_prefix(buf)
            .map_err(|_| EnvelopeError::BufferTooSmall { actual: buf.len() })?;

        let magic = header.magic();
        if magic != ENVELOPE_MAGIC {
            return Err(EnvelopeError::InvalidMagic { actual: magic });
        }
        if header.version() != ENVELOPE_VERSION {
            return Err(EnvelopeError::UnsupportedVersion {
                expected: ENVELOPE_VERSION,
                actual: header.version(),
            });
        }

        let total = header.total_frame_size();
        if enforce_max_frame_bytes && total > MAX_ENVELOPE_FRAME_BYTES {
            return Err(EnvelopeError::FrameTooLarge {
                actual: total,
                max: MAX_ENVELOPE_FRAME_BYTES,
            });
        }
        if buf.len() < total {
            return Err(EnvelopeError::FrameTruncated {
                expected: total,
                actual: buf.len(),
            });
        }
        if buf.len() > total {
            return Err(EnvelopeError::TrailingBytes {
                expected: total,
                actual: buf.len(),
            });
        }

        let meta_len = header.metadata_length();
        let payload_len = header.payload_length();

        let metadata = &rest[..meta_len];
        let payload = &rest[meta_len..meta_len + payload_len];

        Ok(Self {
            frame: &buf[..total],
            header,
            metadata,
            payload,
        })
    }
}

// "Parse, don't validate": parsing guarantees a fully validated envelope or returns an error.
impl<'a> TryFrom<&'a [u8]> for EnvelopeView<'a> {
    type Error = EnvelopeError;

    fn try_from(buf: &'a [u8]) -> Result<Self, Self::Error> {
        Self::parse_inner(buf, true)
    }
}

impl<'a> Deref for EnvelopeView<'a> {
    type Target = [u8];

    #[inline]
    fn deref(&self) -> &Self::Target {
        self.payload
    }
}

impl<'a> AsRef<[u8]> for EnvelopeView<'a> {
    #[inline]
    fn as_ref(&self) -> &[u8] {
        self.payload
    }
}

/// Uniform zero-copy view over an in-flight message, whether enveloped or raw.
///
/// Matches C++ `Backend::MessageView`:
/// - `Enveloped`: validated 18-byte `EnvelopeHeader` + metadata + payload.
/// - `Raw`: bare application payload without a wire header (e.g. leased zero-copy memory).
///
/// Implements `Deref<Target = [u8]>` to access the application payload directly.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum MessageView<'a> {
    Enveloped(EnvelopeView<'a>),
    Raw(&'a [u8]),
    RawTimed(&'a [u8], u64),
}

impl<'a> MessageView<'a> {
    /// Parses a wire frame according to `format`.
    #[inline]
    pub fn parse(buf: &'a [u8], format: PayloadFormat) -> Result<Self, EnvelopeError> {
        Self::parse_with_timestamp(buf, format, 0)
    }

    /// Parses a wire frame according to `format`, attaching `timestamp_ns` when
    /// the frame is raw (e.g. a staged SHM file whose header carries the producer timestamp).
    #[inline]
    pub fn parse_with_timestamp(
        buf: &'a [u8],
        format: PayloadFormat,
        timestamp_ns: u64,
    ) -> Result<Self, EnvelopeError> {
        match format {
            PayloadFormat::Enveloped => EnvelopeView::try_from(buf).map(Self::Enveloped),
            PayloadFormat::Raw if timestamp_ns != 0 => Ok(Self::RawTimed(buf, timestamp_ns)),
            PayloadFormat::Raw => Ok(Self::Raw(buf)),
        }
    }

    /// Parses an `IngressFrame` payload without enforcing `MAX_ENVELOPE_FRAME_BYTES`
    /// (for out-of-band staged SHM files).
    #[inline]
    pub fn parse_unbounded_with_timestamp(
        buf: &'a [u8],
        format: PayloadFormat,
        timestamp_ns: u64,
    ) -> Result<Self, EnvelopeError> {
        match format {
            PayloadFormat::Enveloped => EnvelopeView::parse_unbounded(buf).map(Self::Enveloped),
            PayloadFormat::Raw if timestamp_ns != 0 => Ok(Self::RawTimed(buf, timestamp_ns)),
            PayloadFormat::Raw => Ok(Self::Raw(buf)),
        }
    }

    #[inline]
    pub fn payload(&self) -> &'a [u8] {
        match self {
            Self::Enveloped(v) => v.payload(),
            Self::Raw(bytes) | Self::RawTimed(bytes, _) => bytes,
        }
    }

    /// Returns the complete wire frame if enveloped, or the raw payload bytes otherwise.
    #[inline]
    pub fn frame(&self) -> &'a [u8] {
        match self {
            Self::Enveloped(v) => v.frame(),
            Self::Raw(bytes) | Self::RawTimed(bytes, _) => bytes,
        }
    }

    #[inline]
    pub fn metadata(&self) -> &'a [u8] {
        match self {
            Self::Enveloped(v) => v.metadata(),
            Self::Raw(_) | Self::RawTimed(_, _) => &[],
        }
    }

    #[inline]
    pub fn protocol(&self) -> u8 {
        match self {
            Self::Enveloped(v) => v.protocol(),
            Self::Raw(_) | Self::RawTimed(_, _) => 0,
        }
    }

    #[inline]
    pub fn timestamp_ns(&self) -> u64 {
        match self {
            Self::Enveloped(v) => v.timestamp_ns(),
            Self::Raw(_) => 0,
            Self::RawTimed(_, ts) => *ts,
        }
    }

    #[inline]
    pub fn is_enveloped(&self) -> bool {
        matches!(self, Self::Enveloped(_))
    }

    #[inline]
    pub fn as_envelope(&self) -> Option<&EnvelopeView<'a>> {
        match self {
            Self::Enveloped(v) => Some(v),
            Self::Raw(_) | Self::RawTimed(_, _) => None,
        }
    }

    /// Serializes a complete binary envelope (header + metadata + payload) into `dst`.
    /// Returns the total number of bytes written.
    pub fn pack_into(
        dst: &mut [u8],
        protocol: u8,
        metadata: &[u8],
        payload: &[u8],
        timestamp_ns: u64,
    ) -> Result<usize, EnvelopeError> {
        let meta_len = u16::try_from(metadata.len()).map_err(|_| EnvelopeError::FrameTooLarge {
            actual: HEADER_SIZE + metadata.len() + payload.len(),
            max: MAX_ENVELOPE_FRAME_BYTES,
        })?;
        let payload_len = u32::try_from(payload.len()).map_err(|_| EnvelopeError::FrameTooLarge {
            actual: HEADER_SIZE + metadata.len() + payload.len(),
            max: MAX_ENVELOPE_FRAME_BYTES,
        })?;
        let total = HEADER_SIZE + metadata.len() + payload.len();
        if total > MAX_ENVELOPE_FRAME_BYTES {
            return Err(EnvelopeError::FrameTooLarge {
                actual: total,
                max: MAX_ENVELOPE_FRAME_BYTES,
            });
        }
        if dst.len() < total {
            return Err(EnvelopeError::BufferTooSmall { actual: dst.len() });
        }

        let header = EnvelopeHeader::new(protocol, meta_len, payload_len as u64, timestamp_ns);
        header
            .write_to_prefix(dst)
            .map_err(|_| EnvelopeError::BufferTooSmall { actual: dst.len() })?;

        let meta_end = HEADER_SIZE + metadata.len();
        if !metadata.is_empty() {
            dst[HEADER_SIZE..meta_end].copy_from_slice(metadata);
        }
        if !payload.is_empty() {
            dst[meta_end..total].copy_from_slice(payload);
        }

        Ok(total)
    }

    /// Allocates and serializes a complete binary envelope (header + metadata + payload).
    pub fn pack(
        protocol: u8,
        metadata: &[u8],
        payload: &[u8],
        timestamp_ns: u64,
    ) -> Result<Vec<u8>, EnvelopeError> {
        let total = HEADER_SIZE + metadata.len() + payload.len();
        if total > MAX_ENVELOPE_FRAME_BYTES {
            return Err(EnvelopeError::FrameTooLarge {
                actual: total,
                max: MAX_ENVELOPE_FRAME_BYTES,
            });
        }
        let mut buf = vec![0u8; total];
        Self::pack_into(&mut buf, protocol, metadata, payload, timestamp_ns)?;
        Ok(buf)
    }

    /// Allocates and serializes a raw-protocol envelope (protocol = 0, empty metadata).
    pub fn pack_raw(payload: &[u8], timestamp_ns: u64) -> Result<Vec<u8>, EnvelopeError> {
        Self::pack(0, &[], payload, timestamp_ns)
    }
}

impl<'a> From<EnvelopeView<'a>> for MessageView<'a> {
    #[inline]
    fn from(v: EnvelopeView<'a>) -> Self {
        Self::Enveloped(v)
    }
}

impl<'a> Deref for MessageView<'a> {
    type Target = [u8];

    #[inline]
    fn deref(&self) -> &Self::Target {
        self.payload()
    }
}

impl<'a> AsRef<[u8]> for MessageView<'a> {
    #[inline]
    fn as_ref(&self) -> &[u8] {
        self.payload()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_valid_envelope_parsing() {
        let mut raw = vec![0u8; HEADER_SIZE + 4 + 5];
        let header = EnvelopeHeader::new(10, 4, 5, 999_888_777);
        header.write_to_prefix(&mut raw).unwrap();

        raw[HEADER_SIZE..HEADER_SIZE + 4].copy_from_slice(b"meta");
        raw[HEADER_SIZE + 4..].copy_from_slice(b"hello");

        let view = EnvelopeView::try_from(raw.as_slice()).expect("parse failed");
        assert_eq!(view.protocol(), 10);
        assert_eq!(view.timestamp_ns(), 999_888_777);
        assert_eq!(view.metadata(), b"meta");
        assert_eq!(view.payload(), b"hello");
        assert_eq!(&*view, b"hello");
    }

    #[test]
    fn test_invalid_magic_rejected() {
        let mut raw = vec![0u8; HEADER_SIZE];
        raw[0] = 0xFF;
        assert!(matches!(
            EnvelopeView::try_from(raw.as_slice()),
            Err(EnvelopeError::InvalidMagic { .. })
        ));
    }

    #[test]
    fn test_trailing_bytes_and_raw_message_view() {
        let mut raw = vec![0u8; HEADER_SIZE + 5 + 2];
        let header = EnvelopeHeader::new(1, 0, 5, 42);
        header.write_to_prefix(&mut raw).unwrap();
        raw[HEADER_SIZE..HEADER_SIZE + 5].copy_from_slice(b"hello");

        assert!(matches!(
            EnvelopeView::try_from(raw.as_slice()),
            Err(EnvelopeError::TrailingBytes { expected: 27, actual: 29 })
        ));

        let raw_view = MessageView::parse(b"raw payload", PayloadFormat::Raw).unwrap();
        assert!(!raw_view.is_enveloped());
        assert_eq!(raw_view.payload(), b"raw payload");
    }

    #[test]
    fn test_pack_and_pack_into_roundtrip() {
        let frame = MessageView::pack(7, b"meta", b"payload", 123456).unwrap();
        let parsed = MessageView::parse(&frame, PayloadFormat::Enveloped).unwrap();
        assert!(parsed.is_enveloped());
        assert_eq!(parsed.protocol(), 7);
        assert_eq!(parsed.metadata(), b"meta");
        assert_eq!(parsed.payload(), b"payload");
        assert_eq!(parsed.timestamp_ns(), 123456);

        let raw_frame = MessageView::pack_raw(b"abc", 99).unwrap();
        let raw_parsed = EnvelopeView::try_from(raw_frame.as_slice()).unwrap();
        assert_eq!(raw_parsed.protocol(), 0);
        assert_eq!(raw_parsed.metadata(), b"");
        assert_eq!(raw_parsed.payload(), b"abc");
    }
}
