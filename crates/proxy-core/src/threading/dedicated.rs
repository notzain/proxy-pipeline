use super::ExecutionStrategy;
use crate::channel::{ChannelError, InputChannel, OutputChannel};
use crate::diagnostics::should_log_event_count;
use crate::envelope::EnvelopeView;
use crate::handler::Handler;
use crate::lease::Settlement;
use crate::result::MessageResult;
use crate::scratch::SyncScratch;
use crate::slot::BufferSlot;
use crate::telemetry::{now_epoch_ns, MetricsRegistry};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};
use tracing::{debug, error, warn};

/// Dedicated thread strategy: spawns one dedicated worker thread per input channel.
pub struct DedicatedThreadStrategy {
    step_interval: Duration,
}

impl Default for DedicatedThreadStrategy {
    fn default() -> Self {
        Self {
            step_interval: Duration::from_millis(50),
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
        output_channels: Vec<Box<dyn OutputChannel>>,
        reject_channel: Option<Box<dyn OutputChannel>>,
        handler: Arc<dyn Handler>,
        running: Arc<AtomicBool>,
    ) -> Result<(), Box<dyn std::error::Error>> {
        let shared_output = Arc::new(Mutex::new(output_channels));
        let shared_reject = Arc::new(Mutex::new(reject_channel));
        let mut join_handles = Vec::with_capacity(input_channels.len());
        let step_interval = self.step_interval;

        for mut channel in input_channels {
            let r = running.clone();
            let h = handler.clone();
            let out_ref = shared_output.clone();
            let reject_ref = shared_reject.clone();

            join_handles.push(thread::spawn(move || {
                let mut scratch = SyncScratch::<1>::new();
                let poll_timeout = Some(Duration::from_millis(10));
                let mut last_step = Instant::now();
                let mut invalid_envelope_count: u64 = 0;
                let own_memory = channel.provides_own_memory();

                while r.load(Ordering::Relaxed) {
                    scratch.with_slots(own_memory, |slots| {
                        Self::poll_and_dispatch(
                            channel.as_mut(),
                            &mut slots[0],
                            &out_ref,
                            &reject_ref,
                            h.as_ref(),
                            &mut invalid_envelope_count,
                            poll_timeout,
                        );
                    });

                    if last_step.elapsed() >= step_interval {
                        h.step();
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
    fn poll_and_dispatch(
        channel: &mut dyn InputChannel,
        slot: &mut BufferSlot<'_>,
        shared_output: &Arc<Mutex<Vec<Box<dyn OutputChannel>>>>,
        shared_reject: &Arc<Mutex<Option<Box<dyn OutputChannel>>>>,
        handler: &dyn Handler,
        invalid_envelope_count: &mut u64,
        timeout: Option<Duration>,
    ) {
        let read = match channel.receive_slot(slot, timeout) {
            Ok(n) if n > 0 => n,
            Ok(_) | Err(ChannelError::Timeout) => return,
            Err(e) => {
                error!(channel = %channel.name(), error = %e, "Dedicated poller error");
                return;
            }
        };

        let metrics = MetricsRegistry::global();
        let raw_slice = slot.filled_bytes();
        let view = match EnvelopeView::try_from(raw_slice) {
            Ok(v) => v,
            Err(e) => {
                slot.lease.reject();
                *invalid_envelope_count += 1;
                metrics.counter("messages_dropped_total").increment();
                if should_log_event_count(*invalid_envelope_count) {
                    warn!(
                        channel = %channel.name(),
                        error = %e,
                        count = *invalid_envelope_count,
                        "Discarding malformed envelope"
                    );
                }
                return;
            }
        };

        let now_ns = now_epoch_ns();
        let ts_ns = view.timestamp_ns();
        if ts_ns > 0 && now_ns >= ts_ns {
            metrics.latency_histogram("message_processing_duration_us")
                .observe((now_ns - ts_ns) as f64 / 1000.0);
        }

        metrics.counter("messages_ingress_total").increment();
        metrics.counter("bytes_ingress_total").add(read as u64);

        let result = handler.on_message_received(channel.name(), &view);

        match result {
            MessageResult::Forwarded { channel: target } => {
                let mut outs = shared_output.lock().unwrap();
                if let Some(target_name) = target.as_deref() {
                    if let Some(out) = outs.iter_mut().find(|ch| ch.name() == target_name) {
                        let _ = out.send(raw_slice);
                    }
                } else {
                    for out in outs.iter_mut() {
                        let _ = out.send(raw_slice);
                    }
                }
                slot.lease.settle(Settlement::Ack);
            }
            MessageResult::Consumed => {
                slot.lease.settle(Settlement::Ack);
            }
            MessageResult::Dropped(err) => {
                if let Some(dlq) = shared_reject.lock().unwrap().as_mut() {
                    if let Err(e) = dlq.send(raw_slice) {
                        metrics.counter("dlq_overflow_dropped_total").increment();
                        warn!(
                            reject_channel = %dlq.name(),
                            error = %e,
                            "Reject channel full or write failed"
                        );
                    }
                }
                slot.lease.settle(Settlement::Reject);
                debug!(channel = %channel.name(), error = %err, "Message dropped by handler");
            }
        }
    }
}
