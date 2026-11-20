use super::dispatch::dispatch_received_batch;
use super::ExecutionStrategy;
use crate::channel::{ChannelError, InputChannel, OutputChannel};
use crate::envelope::PayloadFormat;
use crate::handler::Handler;
use crate::lease::Lease;
use crate::scratch::SyncScratch;
use crate::slot::BufferSlot;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};
use tracing::error;

/// Dedicated thread strategy: spawns one dedicated worker thread per input channel.
pub struct DedicatedThreadStrategy {
    step_interval: Duration,
    serialize_handler_access: bool,
}

impl Default for DedicatedThreadStrategy {
    fn default() -> Self {
        Self {
            step_interval: Duration::from_millis(50),
            serialize_handler_access: false,
        }
    }
}

impl DedicatedThreadStrategy {
    pub fn new(serialize_handler_access: bool) -> Self {
        Self {
            step_interval: Duration::from_millis(50),
            serialize_handler_access,
        }
    }
}

impl ExecutionStrategy for DedicatedThreadStrategy {
    fn name(&self) -> &str {
        "dedicated"
    }

    fn execute(
        &self,
        input_channels: Vec<Box<dyn InputChannel>>,
        reject_channel: Option<Box<dyn OutputChannel>>,
        handler: Arc<dyn Handler>,
        running: Arc<AtomicBool>,
    ) -> Result<(), Box<dyn std::error::Error>> {
        const BATCH_SIZE: usize = 32;

        if input_channels.is_empty() {
            let mut last_step = Instant::now();
            while running.load(Ordering::Relaxed) {
                if last_step.elapsed() >= self.step_interval {
                    handler.step();
                    last_step = Instant::now();
                }
                thread::sleep(Duration::from_millis(10));
            }
            return Ok(());
        }

        let shared_reject: Arc<Option<Box<dyn OutputChannel>>> = Arc::new(reject_channel);
        let handler_mutex: Option<Arc<Mutex<()>>> = if self.serialize_handler_access {
            Some(Arc::new(Mutex::new(())))
        } else {
            None
        };
        let mut join_handles = Vec::with_capacity(input_channels.len());
        let step_interval = self.step_interval;

        for (channel_idx, mut channel) in input_channels.into_iter().enumerate() {
            let r = running.clone();
            let h = handler.clone();
            let reject_ref = shared_reject.clone();
            let mtx_ref = handler_mutex.clone();

            join_handles.push(thread::spawn(move || {
                let mut scratch = SyncScratch::<BATCH_SIZE>::new();
                let poll_timeout = Some(Duration::from_millis(10));
                let mut last_step = Instant::now();
                let mut invalid_envelope_count: u64 = 0;
                let own_memory = channel.provides_own_memory();

                while r.load(Ordering::Relaxed) {
                    let dlq = reject_ref.as_deref();
                    let mtx = mtx_ref.as_deref();
                    scratch.with_slots(own_memory, |slots| {
                        Self::poll_batch_and_dispatch(
                            channel.as_mut(),
                            slots,
                            dlq,
                            h.as_ref(),
                            &mut invalid_envelope_count,
                            poll_timeout,
                            mtx,
                        );
                    });

                    if channel_idx == 0 && last_step.elapsed() >= step_interval {
                        if let Some(m) = mtx {
                            let _guard = m.lock().unwrap();
                            h.step();
                        } else {
                            h.step();
                        }
                        last_step = Instant::now();
                    }
                }
            }));
        }

        for handle in join_handles {
            let _ = handle.join();
        }

        Ok(())
    }
}

impl DedicatedThreadStrategy {
    fn poll_batch_and_dispatch(
        channel: &mut dyn InputChannel,
        slots: &mut [BufferSlot<'_>],
        reject_channel: Option<&dyn OutputChannel>,
        handler: &dyn Handler,
        invalid_envelope_count: &mut u64,
        timeout: Option<Duration>,
        handler_mutex: Option<&Mutex<()>>,
    ) {
        let batch_count = match channel.receive_batch(slots, timeout) {
            Ok(n) if n > 0 => n,
            Ok(_) | Err(ChannelError::Timeout) => return,
            Err(e) => {
                error!(channel = %channel.name(), error = %e, "Dedicated poller error");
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
            handler_mutex,
        );
    }
}
