use std::borrow::Cow;
use std::fmt;

/// Strongly-typed diagnostic error indicating why a message was dropped.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DropError {
    pub code: u16,
    pub reason: Cow<'static, str>,
}

impl DropError {
    #[inline]
    pub const fn new(code: u16, reason: &'static str) -> Self {
        Self {
            code,
            reason: Cow::Borrowed(reason),
        }
    }

    #[inline]
    pub fn dynamic(code: u16, reason: impl Into<String>) -> Self {
        Self {
            code,
            reason: Cow::Owned(reason.into()),
        }
    }

    // Common standard drop causes matching C++ conventions
    pub const VALIDATION_FAILED: Self = Self::new(422, "Validation failed");
    pub const MALFORMED_FRAME: Self = Self::new(400, "Malformed envelope frame");
    pub const ROUTE_NOT_FOUND: Self = Self::new(404, "No matching route");
    pub const PAYLOAD_TOO_LARGE: Self = Self::new(413, "Payload exceeds envelope limit");
    pub const INTERNAL_ERROR: Self = Self::new(500, "Internal handler error");
}

impl fmt::Display for DropError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "[Error {}] {}", self.code, self.reason)
    }
}

impl std::error::Error for DropError {}

/// Granular outcome of message processing matching C++ `Backend::MessageResult`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum MessageResult {
    /// Message was forwarded.
    ///
    /// - If `channel` is `Some(target)`, the message is routed strictly to that specific channel.
    /// - If `channel` is `None`, the message is broadcast across all bound output channels.
    Forwarded {
        channel: Option<Cow<'static, str>>,
    },

    /// Message was consumed by a terminal sink (no further routing).
    Consumed,

    /// Message was dropped or rejected with a strongly-typed diagnostic error.
    Dropped(DropError),
}

impl MessageResult {
    #[inline]
    pub fn forwarded() -> Self {
        Self::Forwarded { channel: None }
    }

    #[inline]
    pub fn forward_to(channel: impl Into<Cow<'static, str>>) -> Self {
        Self::Forwarded {
            channel: Some(channel.into()),
        }
    }

    #[inline]
    pub fn dropped(reason: impl Into<Cow<'static, str>>, code: u16) -> Self {
        Self::Dropped(DropError {
            code,
            reason: reason.into(),
        })
    }

    #[inline]
    pub fn is_forwarded(&self) -> bool {
        matches!(self, Self::Forwarded { .. })
    }

    #[inline]
    pub fn is_dropped(&self) -> bool {
        matches!(self, Self::Dropped(_))
    }
}
