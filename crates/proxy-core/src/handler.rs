use crate::backend::Backend;
use crate::config::Config;
use crate::envelope::EnvelopeView;
use crate::result::MessageResult;
use crate::traits::{HandlerProtocol, HandlerRole};
use std::sync::Arc;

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

    /// Invoked whenever a single validated enveloped message arrives on an input channel.
    fn on_message_received(&self, channel_name: &str, message: &EnvelopeView) -> MessageResult;

    /// Invoked when a batch of messages arrives on an input channel.
    ///
    /// By default, processes messages sequentially to maximize instruction cache locality.
    /// Subclasses can override this to implement domain-specific batching, vectorized SIMD
    /// validation, or data-parallel multithreading (e.g. via `rayon::par_iter`).
    fn on_batch_received(
        &self,
        channel_name: &str,
        messages: &[EnvelopeView],
        out_results: &mut [MessageResult],
    ) {
        let count = messages.len().min(out_results.len());
        for i in 0..count {
            out_results[i] = self.on_message_received(channel_name, &messages[i]);
        }
    }

    /// Periodic hook called at a deterministic interval by the execution strategy.
    fn step(&self) {}
}
