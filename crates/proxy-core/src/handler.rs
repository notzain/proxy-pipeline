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
use tracing::{debug, warn};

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
    ///
    /// Pure safe Rust: `MessageView<'_>` borrows directly from `frames` during `on_batch_received`,
    /// then `frames` are settled in place once `on_batch_received` returns.
    fn process_frames(
        &self,
        channel_name: &str,
        frames: &mut [IngressFrame],
        valid_indices: &[usize],
        reject_channel: Option<&dyn OutputChannel>,
        metrics: &DispatchMetrics,
    ) {
        if valid_indices.is_empty() {
            return;
        }

        let count = valid_indices.len();
        let mut results: SmallVec<[MessageResult; 64]> =
            smallvec::smallvec![MessageResult::Consumed; count];

        {
            let mut views: SmallVec<[MessageView<'_>; 64]> =
                SmallVec::with_capacity(count);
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

    /// Periodic hook called at a deterministic interval by the execution strategy.
    fn step(&self) {}
}

/// Fallible constructor trait for handlers built from `Config` and pre-bound `OutputChannel`s.
///
/// Replaces C++-style two-phase `Default + on_configure` so handlers are always fully initialized
/// upon construction and decoupled from `Backend`.
pub trait ConfigurableHandler: Handler + Sized {
    fn from_config(
        config: &Config,
        output_channels: Vec<Box<dyn OutputChannel>>,
    ) -> Result<Self, ProxyError>;
}
