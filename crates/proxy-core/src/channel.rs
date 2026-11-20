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
}

/// Abstract output channel interface for transmitting byte sequences.
pub trait OutputChannel: Send {
    /// Channel logical name.
    fn name(&self) -> &str;

    /// Sends a single message buffer containing an envelope frame.
    fn send(&mut self, data: &[u8]) -> Result<usize, ChannelError>;

    /// Vectored scatter-gather output:
    /// Transmits multiple disjoint slices (e.g. Header + Payload) as a single contiguous
    /// wire message without requiring an intermediate allocation or memory copy.
    fn send_vectored(&mut self, bufs: &[IoSlice<'_>]) -> Result<usize, ChannelError>;

    /// Egress batching:
    /// Transmits multiple independent message frames in one logical dispatch.
    /// Returns the number of frames successfully dispatched.
    fn send_batch(&mut self, frames: &[&[u8]]) -> Result<usize, ChannelError> {
        let mut count = 0;
        for frame in frames {
            self.send(frame)?;
            count += 1;
        }
        Ok(count)
    }
}
