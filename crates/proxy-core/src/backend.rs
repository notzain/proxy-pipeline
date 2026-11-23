use crate::channel::{ChannelError, InputChannel, OutputChannel};
use crate::config::Config;
use crate::result::MessageResult;
use std::sync::Arc;

/// Observer for per-message handler outcomes (e.g. for simulation tracing or wiretapping).
pub trait MessageResultObserver: Send + Sync {
    /// Reports the outcome of processing a message in a handler.
    fn on_message_result(
        &self,
        input_channel: &str,
        raw_message: &[u8],
        result: &MessageResult,
    );
}

/// Abstract backend factory interface capable of instantiating transport channels
/// and exposing lifecycle / optional result-observer hooks.
pub trait Backend: Send + Sync {
    /// Backend identifier name (e.g. "uds", "socket", "shm").
    fn name(&self) -> &str;

    /// Configures the backend from the loaded `Config` before channels are bound.
    fn configure(&self, _config: &Config) -> Result<(), ChannelError> {
        Ok(())
    }

    /// Instantiates an input channel configured from the provided `Config`.
    fn create_input_channel(
        &self,
        name: &str,
        config: &Config,
    ) -> Result<Box<dyn InputChannel>, ChannelError>;

    /// Instantiates an output channel configured from the provided `Config`.
    fn create_output_channel(
        &self,
        name: &str,
        config: &Config,
    ) -> Result<Box<dyn OutputChannel>, ChannelError>;

    /// Invoked by `HandlerRunner` once all channels are bound and the execution strategy has started.
    fn on_handler_started(&self) {}

    /// Returns an optional observer for per-message handler outcomes (e.g. for simulation tracing).
    fn result_observer(&self) -> Option<Arc<dyn MessageResultObserver>> {
        None
    }
}
