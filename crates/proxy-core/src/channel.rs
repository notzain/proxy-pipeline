use crate::envelope::{EnvelopeHeader, MessageView};
use crate::frame::IngressFrame;
use crate::telemetry::now_epoch_ns;
use std::io::IoSlice;
use std::time::Duration;
use thiserror::Error;
use zerocopy::IntoBytes;

#[derive(Error, Debug)]
pub enum ChannelError {
    #[error("I/O error: {0}")]
    Io(#[from] std::io::Error),
    #[error("Timeout while waiting for channel")]
    Timeout,
    #[error("Channel closed")]
    Closed,
    #[error("Envelope formatting error: {0}")]
    Envelope(#[from] crate::envelope::EnvelopeError),
    #[error("Buffer too small: capacity {capacity}, message requires {needed}")]
    BufferTooSmall { capacity: usize, needed: usize },
}

/// Detailed disposition of a message transmission attempt across an `OutputChannel`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ChannelSendStatus {
    Success,
    HighWatermarkReached,
    QueueFull,
    FatalError,
}

impl ChannelSendStatus {
    #[inline]
    pub const fn is_accepted(self) -> bool {
        matches!(self, Self::Success | Self::HighWatermarkReached)
    }
}

/// Abstract input channel interface for receiving zero-copy `IngressFrame` batches.
///
/// Matches C++ `Backend::IInputChannel`.
pub trait InputChannel: Send {
    /// Channel logical name.
    fn name(&self) -> &str;

    /// Drains a batch of incoming messages into `IngressFrame` descriptors.
    fn receive_batch(
        &mut self,
        frames: &mut [IngressFrame],
        timeout: Option<Duration>,
    ) -> Result<usize, ChannelError>;

    /// Convenience wrapper receiving a single `IngressFrame` via `receive_batch()`.
    fn receive_frame(
        &mut self,
        frame: &mut IngressFrame,
        timeout: Option<Duration>,
    ) -> Result<usize, ChannelError> {
        frame.reset();
        let count = self.receive_batch(std::slice::from_mut(frame), timeout)?;
        Ok(if count > 0 { frame.len() } else { 0 })
    }

    /// Signals this input channel to pause message ingestion due to downstream backpressure.
    fn pause_ingress(&mut self) {}

    /// Signals this input channel to resume message ingestion.
    fn resume_ingress(&mut self) {}

    /// Returns true if this input channel's ingress is currently paused.
    fn is_ingress_paused(&self) -> bool {
        false
    }
}

/// Abstract output channel interface for transmitting byte sequences.
pub trait OutputChannel: Send + Sync {
    /// Channel logical name.
    fn name(&self) -> &str;

    /// Sends a single message buffer containing an envelope frame.
    fn send(&self, data: &[u8]) -> Result<usize, ChannelError>;

    /// Sends a single message buffer with rich status feedback (`ChannelSendStatus`).
    fn send_with_status(&self, data: &[u8]) -> ChannelSendStatus {
        match self.send(data) {
            Ok(_) => ChannelSendStatus::Success,
            Err(ChannelError::Timeout) => ChannelSendStatus::QueueFull,
            Err(_) => ChannelSendStatus::FatalError,
        }
    }

    /// Vectored scatter-gather output:
    /// Transmits multiple disjoint slices (e.g. Header + Payload) as a single contiguous
    /// wire message without requiring an intermediate allocation or memory copy.
    fn send_vectored(&self, bufs: &[IoSlice<'_>]) -> Result<usize, ChannelError>;

    /// Sends a single `MessageView` (forwarding its wire frame if enveloped, or framing raw payloads
    /// with a zero-copy vectored header write).
    fn send_message(&self, message: &MessageView<'_>) -> Result<usize, ChannelError> {
        match message {
            MessageView::Enveloped(env) => self.send(env.frame()),
            MessageView::Raw(payload) | MessageView::RawTimed(payload, _) => {
                let header = EnvelopeHeader::new(0, 0, payload.len() as u64, now_epoch_ns());
                self.send_vectored(&[IoSlice::new(header.as_bytes()), IoSlice::new(payload)])
            }
        }
    }

    /// Sends a single `MessageView` with rich status feedback (`ChannelSendStatus`).
    fn send_message_with_status(&self, message: &MessageView<'_>) -> ChannelSendStatus {
        match self.send_message(message) {
            Ok(_) => ChannelSendStatus::Success,
            Err(ChannelError::Timeout) => ChannelSendStatus::QueueFull,
            Err(_) => ChannelSendStatus::FatalError,
        }
    }

    /// Egress batching:
    /// Transmits multiple independent message frames in one logical dispatch.
    /// Returns the number of frames successfully dispatched.
    fn send_batch(&self, frames: &[&[u8]]) -> Result<usize, ChannelError> {
        let mut count = 0;
        for frame in frames {
            self.send(frame)?;
            count += 1;
        }
        Ok(count)
    }

    /// Checks whether the downstream transport endpoint is ready to accept messages.
    ///
    /// Non-blocking probe. Buffering transports (SHM, File) and connectionless transports
    /// return `true` by default; transports with kernel-verified listener presence (UDS)
    /// override this to probe whether a live consumer is bound.
    fn is_ready(&self) -> bool {
        true
    }

    /// Polls [`is_ready`](Self::is_ready) until ready or `timeout` expires.
    fn wait_until_ready(&self, timeout: Duration) -> bool {
        if self.is_ready() {
            return true;
        }
        if timeout.is_zero() {
            return false;
        }
        let deadline = std::time::Instant::now() + timeout;
        let poll_interval = Duration::from_millis(5);
        loop {
            let now = std::time::Instant::now();
            if now >= deadline {
                return self.is_ready();
            }
            let remaining = deadline - now;
            std::thread::sleep(poll_interval.min(remaining));
            if self.is_ready() {
                return true;
            }
        }
    }
}
