use crate::channel::ChannelError;
use crate::config::ConfigError;
use thiserror::Error;

/// Unified error type for `proxy-core` orchestration, configuration, and execution.
#[derive(Error, Debug)]
pub enum ProxyError {
    #[error("I/O error: {0}")]
    Io(#[from] std::io::Error),

    #[error("Configuration error: {0}")]
    Config(#[from] ConfigError),

    #[error("Channel error: {0}")]
    Channel(#[from] ChannelError),

    #[error("Handler error: {0}")]
    Handler(String),

    #[error("Signal setup error: {0}")]
    Signal(String),

    #[error("Execution strategy error: {0}")]
    Strategy(String),
}
