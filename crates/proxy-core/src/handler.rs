use crate::backend::Backend;
use crate::channel::OutputChannel;
use crate::config::Config;
use crate::envelope::MessageView;
use crate::lease::{Lease, Settlement};
use crate::result::MessageResult;
use crate::telemetry::{now_epoch_ns, Counter, Histogram, MetricsRegistry};
use crate::traits::{HandlerProtocol, HandlerRole};
use std::sync::{Arc, OnceLock};
use tracing::{debug, warn};

fn latency_histogram() -> &'static Arc<Histogram> {
    static HIST: OnceLock<Arc<Histogram>> = OnceLock::new();
    HIST.get_or_init(|| MetricsRegistry::global().latency_histogram("message_processing_duration_us"))
}

fn dlq_overflow_counter() -> &'static Arc<Counter> {
    static CNT: OnceLock<Arc<Counter>> = OnceLock::new();
    CNT.get_or_init(|| MetricsRegistry::global().counter("dlq_overflow_dropped_total"))
}

/// Core handler trait matching `Core::Handler::IHandler`.
///
/// Handlers must be `Send + Sync` to support concurrent dispatching across execution strategies.
pub trait Handler: Send + Sync {
    /// Configure hook called during initialization with full backend access.
    /// Matches `IHandler::configure()`. Handlers bind their own output channels here.
    fn on_configure(&mut self, _config: &Config, _backend: &Arc<dyn Backend>) -> Result<(), String> {
        Ok(())
    }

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
    ///
    /// By default, processes messages sequentially to maximize instruction cache locality.
    /// Subclasses can override this to implement domain-specific batching, vectorized SIMD
    /// validation, or data-parallel multithreading (e.g. via `rayon::par_iter`).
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

    /// Dispatches a received batch of messages to the handler, observes latency telemetry,
    /// forwards dropped messages to `reject_channel` (DLQ), and settles all `leases`.
    ///
    /// Matches `Core::Handler::IHandler::processBatch`.
    fn process_batch(
        &self,
        channel_name: &str,
        messages: &[MessageView<'_>],
        leases: &mut [Lease],
        reject_channel: Option<&dyn OutputChannel>,
    ) {
        if messages.is_empty() {
            return;
        }

        let latency_hist = latency_histogram();
        let now_ns = now_epoch_ns();
        for msg in messages {
            let ts_ns = msg.timestamp_ns();
            if ts_ns > 0 && now_ns >= ts_ns {
                let duration_us = (now_ns - ts_ns) as f64 / 1000.0;
                latency_hist.observe(duration_us);
            }
        }

        const INIT_RESULT: MessageResult = MessageResult::Consumed;
        let mut stack_results = [INIT_RESULT; 64];
        let mut heap_results = Vec::new();
        let results: &mut [MessageResult] = if messages.len() <= 64 {
            &mut stack_results[..messages.len()]
        } else {
            heap_results.resize(messages.len(), MessageResult::Consumed);
            &mut heap_results
        };

        self.on_batch_received(channel_name, messages, results);

        let settle_count = leases.len().min(messages.len());
        for i in 0..messages.len() {
            match &results[i] {
                MessageResult::Forwarded { .. } | MessageResult::Consumed => {
                    if i < settle_count {
                        leases[i].settle(Settlement::Ack);
                    }
                }
                MessageResult::Dropped(err) => {
                    if let Some(dlq) = reject_channel {
                        if let Err(e) = dlq.send(messages[i].frame()) {
                            dlq_overflow_counter().increment();
                            warn!(
                                reject_channel = %dlq.name(),
                                error = %e,
                                "Reject channel full or write failed; dropped message discarded"
                            );
                        }
                    }
                    if i < settle_count {
                        leases[i].settle(Settlement::Reject);
                    }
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
