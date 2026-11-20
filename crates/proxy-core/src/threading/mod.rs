pub mod dedicated;
pub mod pool;
pub mod sequential;

pub use dedicated::DedicatedThreadStrategy;
pub use pool::ThreadPoolStrategy;
pub use sequential::SequentialStrategy;

use crate::channel::{InputChannel, OutputChannel};
use crate::handler::Handler;
use std::sync::atomic::AtomicBool;
use std::sync::Arc;

/// Execution strategy contract matching `Core::Threading::IExecutionStrategy`.
pub trait ExecutionStrategy: Send + Sync {
    /// Strategy identifier name (e.g. "sequential", "dedicated", "thread_pool").
    fn name(&self) -> &str;

    /// Executes the ingress and processing loop for the given channels and handler.
    fn execute(
        &self,
        input_channels: Vec<Box<dyn InputChannel>>,
        output_channels: Vec<Box<dyn OutputChannel>>,
        reject_channel: Option<Box<dyn OutputChannel>>,
        handler: Arc<dyn Handler>,
        running: Arc<AtomicBool>,
    ) -> Result<(), Box<dyn std::error::Error>>;
}
