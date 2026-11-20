use std::fmt;

/// High-level operational role of a handler in pipeline topology matching `Core::Handler::HandlerRole`.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum HandlerRole {
    #[default]
    Processor,
    Generator,
    ExternalIngress,
    ExternalEgress,
}

impl HandlerRole {
    pub const fn as_str(&self) -> &'static str {
        match self {
            Self::Processor => "processor",
            Self::Generator => "generator",
            Self::ExternalIngress => "external_ingress",
            Self::ExternalEgress => "external_egress",
        }
    }
}

impl fmt::Display for HandlerRole {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{}", self.as_str())
    }
}

/// Extensible protocol identifier matching `Core::Handler::HandlerProtocol`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct HandlerProtocol(pub &'static str);

impl HandlerProtocol {
    pub const NONE: Self = Self("none");
    pub const UDP: Self = Self("udp");
    pub const TCP: Self = Self("tcp");
    pub const HTTP: Self = Self("http");

    #[inline]
    pub const fn name(&self) -> &'static str {
        self.0
    }
}

impl Default for HandlerProtocol {
    fn default() -> Self {
        Self::NONE
    }
}

impl fmt::Display for HandlerProtocol {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{}", self.0)
    }
}
