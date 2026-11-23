//! Scatter-gather pipeline inspection header and zero-copy view.
//!
//! Matches C++ `Core::Pipeline::InspectionHeader` and `Core::Pipeline::InspectionView`,
//! tunneling original customer/transport metadata behind a 30-byte packed prefix.

use crate::envelope::{EnvelopeError, MessageView};
use zerocopy::{FromBytes, Immutable, IntoBytes, KnownLayout};

/// 64-bit magic identifying an in-flight inspection header (`"PX_INSPC"`).
pub const PIPELINE_INSPECTION_MAGIC: u64 = 0x5058_5F49_4E53_5043;

/// Inspection result verdict matching `Core::Pipeline::InspectionVerdict`.
#[repr(u32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum InspectionVerdict {
    #[default]
    Pending = 0,
    Pass = 1,
    Reject = 2,
    Error = 3,
}

impl InspectionVerdict {
    #[inline]
    pub const fn from_u32(v: u32) -> Option<Self> {
        match v {
            0 => Some(Self::Pending),
            1 => Some(Self::Pass),
            2 => Some(Self::Reject),
            3 => Some(Self::Error),
            _ => None,
        }
    }
}

/// Zero-overhead 30-byte packed pipeline metadata prefix tunneling original headers.
///
/// Matches C++ `Core::Pipeline::InspectionHeader` byte-for-byte.
#[derive(FromBytes, IntoBytes, KnownLayout, Immutable, Clone, Copy, Debug, PartialEq, Eq)]
#[repr(C, packed)]
pub struct InspectionHeader {
    pub magic: u64,
    pub correlation_id: u64,
    pub total_splits: u16,
    pub split_index: u16,
    pub verdict: u32,
    pub error_code: u32,
    pub original_metadata_length: u16,
}

const _: () = assert!(std::mem::size_of::<InspectionHeader>() == 30);

impl Default for InspectionHeader {
    fn default() -> Self {
        Self {
            magic: PIPELINE_INSPECTION_MAGIC,
            correlation_id: 0,
            total_splits: 1,
            split_index: 0,
            verdict: InspectionVerdict::Pending as u32,
            error_code: 0,
            original_metadata_length: 0,
        }
    }
}

impl InspectionHeader {
    #[inline]
    pub fn new(correlation_id: u64, total_splits: u16, split_index: u16) -> Self {
        Self {
            correlation_id,
            total_splits,
            split_index,
            ..Self::default()
        }
    }

    #[inline]
    pub fn verdict(&self) -> Option<InspectionVerdict> {
        InspectionVerdict::from_u32(self.verdict)
    }

    #[inline]
    pub fn set_verdict(&mut self, verdict: InspectionVerdict) {
        self.verdict = verdict as u32;
    }
}

/// Zero-copy, non-owning view wrapper around an in-flight inspection message.
#[derive(Debug, Clone, Copy)]
pub struct InspectionView<'a> {
    message: MessageView<'a>,
    header: InspectionHeader,
}

impl<'a> InspectionView<'a> {
    /// Creates an `InspectionView` if `message` contains a valid `InspectionHeader`.
    pub fn from_message(message: &'a MessageView<'a>) -> Option<Self> {
        let meta = message.metadata();
        let (header, _) = InspectionHeader::read_from_prefix(meta).ok()?;
        if header.magic != PIPELINE_INSPECTION_MAGIC
            || header.total_splits == 0
            || header.split_index >= header.total_splits
        {
            return None;
        }
        Some(Self {
            message: *message,
            header,
        })
    }

    /// Serializes a new binary envelope wrapping `message` with `header` prepended to metadata.
    pub fn pack(
        message: &MessageView<'_>,
        mut header: InspectionHeader,
    ) -> Result<Vec<u8>, EnvelopeError> {
        let orig_meta = message.metadata();
        let orig_len = u16::try_from(orig_meta.len()).map_err(|_| EnvelopeError::FrameTooLarge {
            actual: orig_meta.len(),
            max: u16::MAX as usize,
        })?;

        header.magic = PIPELINE_INSPECTION_MAGIC;
        header.original_metadata_length = orig_len;

        let header_size = std::mem::size_of::<InspectionHeader>();
        let mut combined_meta = Vec::with_capacity(header_size + orig_meta.len());
        combined_meta.extend_from_slice(header.as_bytes());
        combined_meta.extend_from_slice(orig_meta);

        MessageView::pack(
            message.protocol(),
            &combined_meta,
            message.payload(),
            message.timestamp_ns(),
        )
    }

    #[inline]
    pub fn message_view(&self) -> &MessageView<'a> {
        &self.message
    }

    #[inline]
    pub fn header(&self) -> InspectionHeader {
        self.header
    }

    /// Returns a non-owning slice of the original tunneled transport/customer metadata.
    pub fn extract_metadata(&self) -> &'a [u8] {
        let meta = self.message.metadata();
        let hdr_size = std::mem::size_of::<InspectionHeader>();
        if meta.len() <= hdr_size {
            return &[];
        }
        let available = meta.len() - hdr_size;
        let len = (self.header.original_metadata_length as usize).min(available);
        &meta[hdr_size..hdr_size + len]
    }

    /// Safely deserializes the original strongly-typed metadata struct `T` if present.
    pub fn extract_metadata_as<T: FromBytes + Immutable>(&self) -> Option<T> {
        T::read_from_prefix(self.extract_metadata())
            .ok()
            .map(|(v, _)| v)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::envelope::PayloadFormat;
    use crate::metadata::{ProtocolId, UdpMetadata};

    #[test]
    fn test_inspection_pack_and_extract_roundtrip() {
        let udp = UdpMetadata {
            src_port: 9000u16.to_be(),
            dst_port: 8080u16.to_be(),
            ..UdpMetadata::default()
        };
        let raw_env = MessageView::pack(
            ProtocolId::UDP.value(),
            udp.as_bytes(),
            b"<Order/>",
            123456,
        )
        .unwrap();
        let orig_view = MessageView::parse(&raw_env, PayloadFormat::Enveloped).unwrap();

        let mut hdr = InspectionHeader::new(99, 2, 1);
        hdr.set_verdict(InspectionVerdict::Pass);
        let packed = InspectionView::pack(&orig_view, hdr).unwrap();

        let wrapped_view = MessageView::parse(&packed, PayloadFormat::Enveloped).unwrap();
        let insp = InspectionView::from_message(&wrapped_view).expect("valid inspection view");

        let decoded_hdr = insp.header();
        let corr = decoded_hdr.correlation_id;
        let splits = decoded_hdr.total_splits;
        let idx = decoded_hdr.split_index;
        assert_eq!(corr, 99);
        assert_eq!(splits, 2);
        assert_eq!(idx, 1);
        assert_eq!(decoded_hdr.verdict(), Some(InspectionVerdict::Pass));
        assert_eq!(insp.message_view().payload(), b"<Order/>");
        assert_eq!(insp.extract_metadata_as::<UdpMetadata>(), Some(udp));
    }

    #[test]
    fn test_inspection_rejects_invalid_magic_or_splits() {
        let raw_env = MessageView::pack(0, &[0u8; 30], b"hi", 1).unwrap();
        let view = MessageView::parse(&raw_env, PayloadFormat::Enveloped).unwrap();
        assert!(InspectionView::from_message(&view).is_none());

        let bad_hdr = InspectionHeader::new(1, 2, 2); // split_index >= total_splits
        let packed = InspectionView::pack(&view, bad_hdr).unwrap();
        let bad_view = MessageView::parse(&packed, PayloadFormat::Enveloped).unwrap();
        assert!(InspectionView::from_message(&bad_view).is_none());
    }
}
