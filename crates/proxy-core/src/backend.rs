use crate::channel::{ChannelError, InputChannel, OutputChannel};
use crate::config::Config;

/// Abstract backend factory interface capable of instantiating transport channels.
pub trait Backend: Send + Sync {
    /// Backend identifier name (e.g. "uds", "socket", "shm").
    fn name(&self) -> &str;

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
}
