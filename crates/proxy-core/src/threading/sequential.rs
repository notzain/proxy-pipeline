use super::dispatch::dispatch_received_batch;
use super::ExecutionStrategy;
use crate::channel::{ChannelError, InputChannel, OutputChannel};
use crate::envelope::PayloadFormat;
use crate::handler::Handler;
use crate::lease::Lease;
use crate::scratch::SyncScratch;
use crate::slot::BufferSlot;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};
use tracing::error;

/// Single-threaded sequential execution strategy.
pub struct SequentialStrategy {
    poll_timeout: Duration,
    step_interval: Duration,
}

impl Default for SequentialStrategy {
    fn default() -> Self {
        Self {
            poll_timeout: Duration::from_millis(10),
            step_interval: Duration::from_millis(50),
        }
    }
}

impl ExecutionStrategy for SequentialStrategy {
    fn name(&self) -> &str {
        "sequential"
    }

    fn execute(
        &self,
        mut input_channels: Vec<Box<dyn InputChannel>>,
        reject_channel: Option<Box<dyn OutputChannel>>,
        handler: Arc<dyn Handler>,
        running: Arc<AtomicBool>,
    ) -> Result<(), Box<dyn std::error::Error>> {
        const BATCH_SIZE: usize = 32;

        let mut scratch = SyncScratch::<BATCH_SIZE>::new();
        let mut last_step = Instant::now();
        let mut invalid_envelope_count: u64 = 0;
        let dlq = reject_channel.as_deref();

        while running.load(Ordering::Relaxed) {
            for channel in &mut input_channels {
                if !running.load(Ordering::Relaxed) {
                    break;
                }
                let own_memory = channel.provides_own_memory();
                let h = handler.as_ref();
                let inv = &mut invalid_envelope_count;
                let timeout = self.poll_timeout;

                scratch.with_slots(own_memory, |slots| {
                    Self::poll_batch_and_dispatch(
                        channel.as_mut(),
                        slots,
                        dlq,
                        h,
                        inv,
                        timeout,
                    );
                });
            }

            if last_step.elapsed() >= self.step_interval {
                handler.step();
                last_step = Instant::now();
            }
        }

        Ok(())
    }
}

impl SequentialStrategy {
    fn poll_batch_and_dispatch(
        channel: &mut dyn InputChannel,
        slots: &mut [BufferSlot<'_>],
        reject_channel: Option<&dyn OutputChannel>,
        handler: &dyn Handler,
        invalid_envelope_count: &mut u64,
        timeout: Duration,
    ) {
        let batch_count = match channel.receive_batch(slots, Some(timeout)) {
            Ok(n) if n > 0 => n,
            Ok(_) | Err(ChannelError::Timeout) => return,
            Err(e) => {
                error!(channel = %channel.name(), error = %e, "Channel batch receive error");
                return;
            }
        };

        let mut leases: [Lease; 32] = std::array::from_fn(|_| Lease::empty());
        let mut formats = [PayloadFormat::Enveloped; 32];
        let mut raw_messages: [&[u8]; 32] = [&[]; 32];

        let count = batch_count.min(32);
        for i in 0..count {
            leases[i] = std::mem::take(&mut slots[i].lease);
            formats[i] = slots[i].format();
        }
        for i in 0..count {
            raw_messages[i] = slots[i].filled_bytes();
        }

        dispatch_received_batch(
            handler,
            channel.name(),
            &raw_messages[..count],
            &formats[..count],
            &mut leases[..count],
            reject_channel,
            invalid_envelope_count,
            None,
        );
    }
}
