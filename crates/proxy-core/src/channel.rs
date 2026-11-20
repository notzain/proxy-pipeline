use crate::envelope::MessageView;
use crate::slot::BufferSlot;
use std::io::IoSlice;
use std::time::Duration;
use thiserror::Error;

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

/// Abstract input channel interface for receiving enveloped messages.
pub trait InputChannel: Send {
    /// Channel logical name.
    fn name(&self) -> &str;

    /// Returns true if this channel supplies its own memory via leased zero-copy views
    /// (`slot.assign_leased(...)`) and never writes into `slot.buffer` (e.g. SHM, Vendor SDK).
    ///
    /// Matches C++ `IInputChannel::providesOwnMemory()`.
    fn provides_own_memory(&self) -> bool {
        false
    }

    /// Attempts to receive a single message frame into `buffer` within `timeout`.
    /// Returns the number of bytes read.
    fn receive(&mut self, buffer: &mut [u8], timeout: Option<Duration>) -> Result<usize, ChannelError>;

    /// Receives one message into a cohesive `BufferSlot`, attaching an ownership lease if required.
    /// Default implementation delegates to `receive(slot.buffer)`.
    fn receive_slot(&mut self, slot: &mut BufferSlot<'_>, timeout: Option<Duration>) -> Result<usize, ChannelError> {
        let read = self.receive(slot.buffer, timeout)?;
        slot.size = read;
        Ok(read)
    }

    /// Ingress batching:
    /// Drains a batch of incoming messages into pre-allocated destination buffer slots.
    ///
    /// Transports that do not require leases write directly into each `slot.buffer`,
    /// set `slot.size`, and leave `slot.lease` inactive.
    /// Transports with zero-copy or externally managed memory attach an active `Lease`
    /// via `slot.assign_leased()` or set `slot.lease`.
    fn receive_batch(
        &mut self,
        slots: &mut [BufferSlot<'_>],
        timeout: Option<Duration>,
    ) -> Result<usize, ChannelError> {
        if slots.is_empty() {
            return Ok(0);
        }
        let read = self.receive_slot(&mut slots[0], timeout)?;
        Ok(if read > 0 { 1 } else { 0 })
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

    /// Sends a single `MessageView` (forwarding its wire frame if enveloped, or raw bytes).
    fn send_message(&self, message: &MessageView<'_>) -> Result<usize, ChannelError> {
        self.send(message.frame())
    }

    /// Sends a single `MessageView` with rich status feedback (`ChannelSendStatus`).
    fn send_message_with_status(&self, message: &MessageView<'_>) -> ChannelSendStatus {
        self.send_with_status(message.frame())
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
}
