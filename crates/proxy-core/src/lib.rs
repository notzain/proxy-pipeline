pub mod diagnostics;
pub mod frame;
pub mod lease;
pub mod pool;
pub mod pool_window;
pub mod telemetry;

pub mod backend;
pub mod channel;
pub mod config;
pub mod envelope;
pub mod handler;
pub mod logging;
pub mod result;
pub mod runner;
pub mod threading;
pub mod traits;

pub use backend::Backend;
pub use channel::{ChannelError, ChannelSendStatus, InputChannel, OutputChannel};
pub use config::Config;
pub use diagnostics::should_log_event_count;
pub use envelope::{
    EnvelopeError, EnvelopeHeader, EnvelopeView, MessageView, PayloadFormat,
    MAX_ENVELOPE_FRAME_BYTES,
};
pub use frame::{FrameBacking, IngressFrame};
pub use handler::Handler;
pub use lease::{DeleterFn, Lease, Settlement, Settler, SettlerFn};
pub use logging::init_default;
pub use pool::{BufferPool, PooledBuffer};
pub use pool_window::StagedPoolWindow;
pub use result::MessageResult;
pub use runner::HandlerRunner;
pub use telemetry::{Counter, Histogram, MetricsRegistry};
pub use threading::{
    DedicatedThreadStrategy, ExecutionStrategy, SequentialStrategy, ThreadPoolStrategy,
};
pub use traits::{HandlerProtocol, HandlerRole};
