use crate::backend::MessageResultObserver;
use crate::channel::OutputChannel;
use crate::config::Config;
use crate::envelope::MessageView;
use crate::error::ProxyError;
use crate::frame::IngressFrame;
use crate::lease::Settlement;
use crate::result::MessageResult;
use crate::telemetry::now_epoch_ns;
use crate::traits::{HandlerProtocol, HandlerRole};
use metrics::{counter, histogram, Counter, Histogram};
use smallvec::SmallVec;
use std::time::Duration;
use tracing::{debug, warn};

/// Scheduling directive returned by [`Handler::step`].
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum StepAction {
    /// Invoke `step()` again immediately without sleeping.
    RepeatNow,
    /// Wait the given duration after `step()` returns before invoking it again (fixed delay).
    RepeatAfter(Duration),
    /// Maintain a fixed cadence relative to when `step()` started (fixed rate).
    RepeatEvery(Duration),
    /// Stop invoking `step()` while keeping the handler alive for input channels.
    RepeatNever,
}

/// Pre-resolved `metrics` facade handles for the hot dispatch path.
#[derive(Clone)]
pub struct DispatchMetrics {
    pub messages_ingress: Counter,
    pub bytes_ingress: Counter,
    pub messages_dropped: Counter,
    pub processing_latency_us: Histogram,
    pub dlq_overflow_dropped: Counter,
}

impl DispatchMetrics {
    pub fn new() -> Self {
        Self {
            messages_ingress: counter!("messages_ingress_total"),
            bytes_ingress: counter!("bytes_ingress_total"),
            messages_dropped: counter!("messages_dropped_total"),
            processing_latency_us: histogram!("message_processing_duration_us"),
            dlq_overflow_dropped: counter!("dlq_overflow_dropped_total"),
        }
    }
}

impl Default for DispatchMetrics {
    fn default() -> Self {
        Self::new()
    }
}

/// Core handler trait matching `Core::Handler::IHandler`.
///
/// Handlers must be `Send + Sync` to support concurrent dispatching across execution strategies.
pub trait Handler: Send + Sync {
    /// Declares the high-level operational role of this handler in pipeline topology.
    fn role(&self) -> HandlerRole {
        HandlerRole::Processor
    }

    /// Declares the external network or application protocol utilized by this handler.
    fn protocol(&self) -> HandlerProtocol {
        HandlerProtocol::NONE
    }

    /// Invoked whenever a single validated message arrives on an input channel.
    fn on_message_received(&self, channel_name: &str, message: &MessageView<'_>) -> MessageResult;

    /// Invoked when a batch of messages arrives on an input channel.
    fn on_batch_received(
        &self,
        channel_name: &str,
        messages: &[MessageView<'_>],
        out_results: &mut [MessageResult],
    ) {
        let count = messages.len().min(out_results.len());
        for i in 0..count {
            out_results[i] = self.on_message_received(channel_name, &messages[i]);
        }
    }

    /// Dispatches a validated slice of `IngressFrame`s to `on_batch_received`, observes latency
    /// telemetry, forwards dropped messages to `reject_channel` (DLQ), and settles every frame.
    fn process_frames(
        &self,
        channel_name: &str,
        frames: &mut [IngressFrame],
        valid_indices: &[usize],
        reject_channel: Option<&dyn OutputChannel>,
        observer: Option<&dyn MessageResultObserver>,
        metrics: &DispatchMetrics,
    ) {
        if valid_indices.is_empty() {
            return;
        }

        let count = valid_indices.len();
        let mut results: SmallVec<[MessageResult; 64]> =
            smallvec::smallvec![MessageResult::Consumed; count];

        {
            let mut views: SmallVec<[MessageView<'_>; 64]> = SmallVec::with_capacity(count);
            let now_ns = now_epoch_ns();
            for &idx in valid_indices {
                let view = frames[idx]
                    .resolve_message_view()
                    .expect("validated frame must parse");
                let ts_ns = view.timestamp_ns();
                if ts_ns > 0 && now_ns >= ts_ns {
                    metrics
                        .processing_latency_us
                        .record((now_ns - ts_ns) as f64 / 1000.0);
                }
                views.push(view);
            }

            self.on_batch_received(channel_name, &views, &mut results);
        }

        for (k, &idx) in valid_indices.iter().enumerate() {
            if let Some(obs) = observer {
                obs.on_message_result(channel_name, frames[idx].payload(), &results[k]);
            }
            match &results[k] {
                MessageResult::Forwarded { .. } | MessageResult::Consumed => {
                    frames[idx].settle(Settlement::Ack);
                }
                MessageResult::Dropped(err) => {
                    if let Some(dlq) = reject_channel {
                        let frame_bytes = frames[idx]
                            .resolve_message_view()
                            .map(|v| v.frame())
                            .unwrap_or_else(|_| frames[idx].payload());
                        if let Err(e) = dlq.send(frame_bytes) {
                            metrics.dlq_overflow_dropped.increment(1);
                            warn!(
                                reject_channel = %dlq.name(),
                                error = %e,
                                "Reject channel full or write failed; dropped message discarded"
                            );
                        }
                    }
                    frames[idx].settle(Settlement::Reject);
                    debug!(
                        channel = %channel_name,
                        error = %err,
                        "Message dropped by handler"
                    );
                }
            }
        }
    }

    /// Periodic hook called by the execution strategy according to the returned [`StepAction`].
    /// Defaults to [`StepAction::RepeatNever`].
    fn step(&self) -> StepAction {
        StepAction::RepeatNever
    }
}

/// Forwards a single `MessageView` to `channel`, returning `Forwarded` on success or `Dropped(503)` on failure.
pub fn forward_one(channel: &dyn OutputChannel, message: &MessageView<'_>) -> MessageResult {
    match channel.send(message.frame()) {
        Ok(_) => MessageResult::forwarded(),
        Err(e) => {
            warn!(channel = %channel.name(), error = %e, "Failed to forward message");
            MessageResult::dropped("Egress output channel send failure", 503)
        }
    }
}

/// Batched egress helper: sends all messages marked `Forwarded` in `results` via `channel.send_batch()`.
/// Any message that fails to send is flipped to `Dropped(503)` so `process_frames` routes it to DLQ
/// and settles `Settlement::Reject`.
pub fn forward_selected_batch(
    channel: &dyn OutputChannel,
    messages: &[MessageView<'_>],
    results: &mut [MessageResult],
) {
    let count = messages.len().min(results.len());
    let mut batch: SmallVec<[&[u8]; 64]> = SmallVec::with_capacity(count);
    let mut indices: SmallVec<[usize; 64]> = SmallVec::with_capacity(count);

    for i in 0..count {
        if results[i].is_forwarded() {
            batch.push(messages[i].frame());
            indices.push(i);
        }
    }

    if batch.is_empty() {
        return;
    }

    let sent = match channel.send_batch(&batch) {
        Ok(n) => n,
        Err(e) => {
            warn!(channel = %channel.name(), error = %e, count = batch.len(), "Failed to forward validated batch");
            0
        }
    };

    for &idx in &indices[sent..] {
        results[idx] = MessageResult::dropped("Egress output channel send failure", 503);
    }
}

/// Fallible constructor trait for handlers built from `Config` and pre-bound `OutputChannel`s.
pub trait ConfigurableHandler: Handler + Sized {
    fn from_config(
        config: &Config,
        output_channels: Vec<Box<dyn OutputChannel>>,
    ) -> Result<Self, ProxyError>;
}
