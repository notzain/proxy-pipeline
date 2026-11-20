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
use std::sync::Arc;
use std::time::{Duration, Instant};
use tracing::{debug, error, warn};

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
        mut output_channels: Vec<Box<dyn OutputChannel>>,
        mut reject_channel: Option<Box<dyn OutputChannel>>,
        handler: Arc<dyn Handler>,
        running: Arc<AtomicBool>,
    ) -> Result<(), Box<dyn std::error::Error>> {
        const BATCH_SIZE: usize = 32;

        let mut scratch = SyncScratch::<BATCH_SIZE>::new();
        let mut out_results = vec![MessageResult::forwarded(); BATCH_SIZE];
        let mut last_step = Instant::now();
        let mut invalid_envelope_count: u64 = 0;

        while running.load(Ordering::Relaxed) {
            for channel in &mut input_channels {
                let own_memory = channel.provides_own_memory();
                let outs = &mut output_channels;
                let dlq = reject_channel.as_deref_mut();
                let h = handler.as_ref();
                let res = &mut out_results;
                let inv = &mut invalid_envelope_count;
                let timeout = self.poll_timeout;

                scratch.with_slots(own_memory, |slots| {
                    Self::poll_batch_and_dispatch(
                        channel.as_mut(),
                        slots,
                        outs,
                        dlq,
                        h,
                        res,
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
    #[allow(clippy::too_many_arguments)]
    fn poll_batch_and_dispatch(
        channel: &mut dyn InputChannel,
        slots: &mut [BufferSlot<'_>],
        output_channels: &mut [Box<dyn OutputChannel>],
        mut reject_channel: Option<&mut (dyn OutputChannel + 'static)>,
        handler: &dyn Handler,
        out_results: &mut [MessageResult],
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

        let metrics = MetricsRegistry::global();
        let msg_ingress = metrics.counter("messages_ingress_total");
        let bytes_ingress = metrics.counter("bytes_ingress_total");
        let msg_dropped = metrics.counter("messages_dropped_total");
        let latency_hist = metrics.latency_histogram("message_processing_duration_us");

        let mut views = Vec::with_capacity(batch_count);
        let mut valid_indices = Vec::with_capacity(batch_count);
        let mut batch_bytes = 0;
        let now_ns = now_epoch_ns();

        for (idx, slot) in slots.iter_mut().enumerate().take(batch_count) {
            let bytes = slot.filled_bytes();
            match EnvelopeView::try_from(bytes) {
                Ok(v) => {
                    let ts_ns = v.timestamp_ns();
                    if ts_ns > 0 && now_ns >= ts_ns {
                        let duration_us = (now_ns - ts_ns) as f64 / 1000.0;
                        latency_hist.observe(duration_us);
                    }
                    batch_bytes += bytes.len();
                    views.push(v);
                    valid_indices.push(idx);
                }
                Err(e) => {
                    slot.lease.reject();
                    *invalid_envelope_count += 1;
                    msg_dropped.increment();
                    if should_log_event_count(*invalid_envelope_count) {
                        warn!(
                            channel = %channel.name(),
                            error = %e,
                            count = *invalid_envelope_count,
                            "Discarding malformed envelope"
                        );
                    }
                }
            }
        }

        if views.is_empty() {
            return;
        }

        let processed = views.len();
        msg_ingress.add(processed as u64);
        bytes_ingress.add(batch_bytes as u64);

        handler.on_batch_received(channel.name(), &views, &mut out_results[..processed]);

        for i in 0..processed {
            let slot_idx = valid_indices[i];
            let slot = &mut slots[slot_idx];
            let raw_bytes = slot.filled_bytes();

            match &out_results[i] {
                MessageResult::Forwarded { channel: target } => {
                    let mut retries = 0;
                    while retries < 10 {
                        match Self::dispatch_forwarded(raw_bytes, target.as_deref(), output_channels) {
                            true => break,
                            false => {
                                retries += 1;
                                std::thread::yield_now();
                            }
                        }
                    }
                    slot.lease.settle(Settlement::Ack);
                }
                MessageResult::Consumed => {
                    slot.lease.settle(Settlement::Ack);
                }
                MessageResult::Dropped(err) => {
                    if let Some(dlq) = reject_channel.as_deref_mut() {
                        if let Err(e) = dlq.send(raw_bytes) {
                            metrics.counter("dlq_overflow_dropped_total").increment();
                            warn!(
                                reject_channel = %dlq.name(),
                                error = %e,
                                "Reject channel full or write failed; dropped message discarded"
                            );
                        }
                    }
                    slot.lease.settle(Settlement::Reject);
                    debug!(
                        channel = %channel.name(),
                        error = %err,
                        "Message dropped by handler"
                    );
                }
            }
        }
    }

    fn dispatch_forwarded(
        frame: &[u8],
        target_channel: Option<&str>,
        output_channels: &mut [Box<dyn OutputChannel>],
    ) -> bool {
        if output_channels.is_empty() {
            warn!("Handler forwarded message but no output channels are bound");
            return true;
        }

        if let Some(target) = target_channel {
            let found = output_channels.iter_mut().find(|ch| ch.name() == target);
            if let Some(out) = found {
                match out.send(frame) {
                    Ok(_) => true,
                    Err(e) => {
                        error!(channel = %out.name(), error = %e, "Targeted send failed");
                        false
                    }
                }
            } else {
                warn!(target, "Target output channel not found in bound channels");
                true
            }
        } else {
            let mut all_ok = true;
            for out in output_channels.iter_mut() {
                if let Err(e) = out.send(frame) {
                    error!(channel = %out.name(), error = %e, "Broadcast send failed");
                    all_ok = false;
                }
            }
            all_ok
        }
    }
}
