//! Simple, structured logging initialization wrapper.

use tracing_subscriber::EnvFilter;

/// Initializes tracing subscriber with stdout formatting and RUST_LOG env filter (defaulting to "info").
pub fn init_default() {
    let filter = EnvFilter::try_from_default_env().unwrap_or_else(|_| EnvFilter::new("info"));
    let _ = tracing_subscriber::fmt().with_env_filter(filter).try_init();
}
