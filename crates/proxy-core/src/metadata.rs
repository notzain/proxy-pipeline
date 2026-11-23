//! Decentralized protocol metadata definitions and runtime reflection catalog.
//!
//! Matches C++ `Backend::ProtocolId`, `Core::Net::UdpMetadata`, `Core::Net::TcpMetadata`,
//! and `Core::Metadata::MetadataCatalog`, using `zerocopy` for safe zero-copy parsing and
//! `serde_json::Value` for dynamic field inspection.

use rustc_hash::FxHashMap;
use serde_json::{json, Value};
use std::sync::{OnceLock, RwLock};
use zerocopy::{FromBytes, Immutable, IntoBytes, KnownLayout};

/// Strongly-typed 8-bit protocol identifier matching `Backend::ProtocolId`.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Default)]
#[repr(transparent)]
pub struct ProtocolId(pub u8);

impl ProtocolId {
    /// Unadorned/raw pipeline payload (0).
    pub const RAW: Self = Self(0);
    /// IANA IPPROTO_TCP (6).
    pub const TCP: Self = Self(6);
    /// IANA IPPROTO_UDP (17).
    pub const UDP: Self = Self(17);

    #[inline]
    pub const fn value(self) -> u8 {
        self.0
    }
}

impl From<u8> for ProtocolId {
    #[inline]
    fn from(v: u8) -> Self {
        Self(v)
    }
}

/// Trait implemented by strongly-typed binary protocol metadata structs so they can be
/// registered in `MetadataCatalog` for runtime JSON/field reflection.
pub trait ProtocolMetadata: FromBytes + Immutable + Sized + 'static {
    const PROTOCOL: ProtocolId;

    fn to_json_value(&self) -> Value;

    fn get_field(&self, field: &str) -> Option<Value> {
        self.to_json_value().get(field).cloned()
    }
}

/// Network transport metadata captured by UDP Ingress and restored at UDP Egress.
///
/// Matches C++ `Core::Net::UdpMetadata` (48 bytes; IP/port fields in network byte order).
#[derive(FromBytes, IntoBytes, KnownLayout, Immutable, Clone, Copy, Debug, PartialEq, Eq)]
#[repr(C)]
pub struct UdpMetadata {
    pub src_ip: u32,
    pub src_port: u16,
    pub dst_port: u16,
    pub dst_ip: u32,
    pub src_ipv6: [u8; 16],
    pub dst_ipv6: [u8; 16],
    pub address_family: u8,
    pub reserved: [u8; 3],
}

const _: () = assert!(std::mem::size_of::<UdpMetadata>() == 48);

impl Default for UdpMetadata {
    fn default() -> Self {
        Self {
            src_ip: 0,
            src_port: 0,
            dst_port: 0,
            dst_ip: 0,
            src_ipv6: [0; 16],
            dst_ipv6: [0; 16],
            address_family: 4,
            reserved: [0; 3],
        }
    }
}

impl ProtocolMetadata for UdpMetadata {
    const PROTOCOL: ProtocolId = ProtocolId::UDP;

    fn to_json_value(&self) -> Value {
        json!({
            "src_ip": self.src_ip,
            "src_port": self.src_port,
            "dst_port": self.dst_port,
            "dst_ip": self.dst_ip,
            "address_family": self.address_family,
        })
    }

    fn get_field(&self, field: &str) -> Option<Value> {
        match field {
            "src_ip" => Some(json!(self.src_ip)),
            "src_port" => Some(json!(self.src_port)),
            "dst_port" => Some(json!(self.dst_port)),
            "dst_ip" => Some(json!(self.dst_ip)),
            "address_family" => Some(json!(self.address_family)),
            _ => None,
        }
    }
}

/// Network transport metadata captured by TCP Ingress and restored at TCP Egress.
///
/// Matches C++ `Core::Net::TcpMetadata` (48 bytes; IP/port fields in network byte order).
#[derive(FromBytes, IntoBytes, KnownLayout, Immutable, Clone, Copy, Debug, PartialEq, Eq)]
#[repr(C)]
pub struct TcpMetadata {
    pub src_ip: u32,
    pub src_port: u16,
    pub dst_port: u16,
    pub dst_ip: u32,
    pub src_ipv6: [u8; 16],
    pub dst_ipv6: [u8; 16],
    pub address_family: u8,
    pub framing_mode: u8,
    pub reserved: [u8; 2],
}

const _: () = assert!(std::mem::size_of::<TcpMetadata>() == 48);

impl Default for TcpMetadata {
    fn default() -> Self {
        Self {
            src_ip: 0,
            src_port: 0,
            dst_port: 0,
            dst_ip: 0,
            src_ipv6: [0; 16],
            dst_ipv6: [0; 16],
            address_family: 4,
            framing_mode: 0,
            reserved: [0; 2],
        }
    }
}

impl ProtocolMetadata for TcpMetadata {
    const PROTOCOL: ProtocolId = ProtocolId::TCP;

    fn to_json_value(&self) -> Value {
        json!({
            "src_ip": self.src_ip,
            "src_port": self.src_port,
            "dst_port": self.dst_port,
            "dst_ip": self.dst_ip,
            "address_family": self.address_family,
            "framing_mode": self.framing_mode,
        })
    }

    fn get_field(&self, field: &str) -> Option<Value> {
        match field {
            "src_ip" => Some(json!(self.src_ip)),
            "src_port" => Some(json!(self.src_port)),
            "dst_port" => Some(json!(self.dst_port)),
            "dst_ip" => Some(json!(self.dst_ip)),
            "address_family" => Some(json!(self.address_family)),
            "framing_mode" => Some(json!(self.framing_mode)),
            _ => None,
        }
    }
}

type ToJsonFn = fn(&[u8]) -> Option<Value>;
type GetFieldFn = fn(&[u8], &str) -> Option<Value>;

struct MetadataEntry {
    to_json: ToJsonFn,
    get_field: GetFieldFn,
}

/// Decentralized runtime reflection catalog for protocol metadata structs.
pub struct MetadataCatalog {
    entries: RwLock<FxHashMap<u8, MetadataEntry>>,
}

impl Default for MetadataCatalog {
    fn default() -> Self {
        Self::new()
    }
}

impl MetadataCatalog {
    /// Creates a new catalog pre-populated with built-in Core metadata types (`UdpMetadata`, `TcpMetadata`).
    pub fn new() -> Self {
        let catalog = Self {
            entries: RwLock::new(FxHashMap::default()),
        };
        catalog.register::<UdpMetadata>();
        catalog.register::<TcpMetadata>();
        catalog
    }

    /// Returns the process-wide singleton `MetadataCatalog`.
    pub fn global() -> &'static Self {
        static INSTANCE: OnceLock<MetadataCatalog> = OnceLock::new();
        INSTANCE.get_or_init(Self::new)
    }

    /// Registers a `ProtocolMetadata` type for dynamic reflection.
    pub fn register<T: ProtocolMetadata>(&self) {
        let entry = MetadataEntry {
            to_json: |bytes| {
                T::read_from_prefix(bytes)
                    .ok()
                    .map(|(m, _)| m.to_json_value())
            },
            get_field: |bytes, field| {
                T::read_from_prefix(bytes)
                    .ok()
                    .and_then(|(m, _)| m.get_field(field))
            },
        };
        self.entries
            .write()
            .expect("MetadataCatalog lock poisoned")
            .insert(T::PROTOCOL.value(), entry);
    }

    /// Converts raw metadata bytes for `protocol` into a `serde_json::Value`.
    pub fn to_json(&self, protocol: impl Into<ProtocolId>, bytes: &[u8]) -> Option<Value> {
        let proto = protocol.into().value();
        let guard = self.entries.read().expect("MetadataCatalog lock poisoned");
        let entry = guard.get(&proto)?;
        (entry.to_json)(bytes)
    }

    /// Extracts a single field from raw metadata bytes by name.
    pub fn get_field(
        &self,
        protocol: impl Into<ProtocolId>,
        bytes: &[u8],
        field: &str,
    ) -> Option<Value> {
        let proto = protocol.into().value();
        let guard = self.entries.read().expect("MetadataCatalog lock poisoned");
        let entry = guard.get(&proto)?;
        (entry.get_field)(bytes, field)
    }

    /// Formats metadata bytes into a JSON string (`"{}"` if unknown or invalid).
    pub fn format_json(
        &self,
        protocol: impl Into<ProtocolId>,
        bytes: &[u8],
        pretty: bool,
    ) -> String {
        match self.to_json(protocol, bytes) {
            Some(val) if pretty => serde_json::to_string_pretty(&val).unwrap_or_else(|_| "{}".into()),
            Some(val) => serde_json::to_string(&val).unwrap_or_else(|_| "{}".into()),
            None => "{}".to_string(),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_udp_and_tcp_metadata_reflection() {
        let catalog = MetadataCatalog::new();

        let udp = UdpMetadata {
            src_ip: 0x7F00_0001u32.to_be(),
            src_port: 12345u16.to_be(),
            dst_port: 8080u16.to_be(),
            dst_ip: 0x7F00_0001u32.to_be(),
            ..UdpMetadata::default()
        };
        let udp_bytes = udp.as_bytes();

        let json_val = catalog.to_json(ProtocolId::UDP, udp_bytes).unwrap();
        assert_eq!(json_val["address_family"], 4);
        assert_eq!(
            catalog.get_field(ProtocolId::UDP, udp_bytes, "src_port"),
            Some(json!(udp.src_port))
        );
        assert_eq!(
            catalog.get_field(ProtocolId::UDP, udp_bytes, "nonexistent"),
            None
        );

        let tcp = TcpMetadata {
            framing_mode: 4,
            ..TcpMetadata::default()
        };
        assert_eq!(
            catalog.get_field(ProtocolId::TCP, tcp.as_bytes(), "framing_mode"),
            Some(json!(4))
        );
        assert_eq!(catalog.format_json(ProtocolId::RAW, &[], false), "{}");
    }

    #[test]
    fn test_custom_metadata_registration() {
        #[derive(FromBytes, IntoBytes, KnownLayout, Immutable, Clone, Copy)]
        #[repr(C)]
        struct CustomMeta {
            seq: u64,
        }
        impl ProtocolMetadata for CustomMeta {
            const PROTOCOL: ProtocolId = ProtocolId(200);
            fn to_json_value(&self) -> Value {
                json!({ "seq": self.seq })
            }
        }

        let catalog = MetadataCatalog::new();
        catalog.register::<CustomMeta>();
        let meta = CustomMeta { seq: 42 };
        assert_eq!(
            catalog.get_field(200u8, meta.as_bytes(), "seq"),
            Some(json!(42))
        );
    }
}
