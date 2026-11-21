use crate::ring_buffer::{ShmInputChannel, ShmOutputChannel, DEFAULT_CAPACITY};
use proxy_core::backend::Backend;
use proxy_core::channel::{ChannelError, InputChannel, OutputChannel};
use proxy_core::config::Config;

/// Shared Memory (SHM) transport backend factory.
#[derive(Debug, Default)]
pub struct ShmBackend;

impl ShmBackend {
    fn channel_path(name: &str, config: &Config) -> String {
        config
            .get::<String>(&format!("channel.{}.path", name))
            .or_else(|| config.get::<String>("shm.path"))
            .unwrap_or_else(|| format!("/tmp/proxy_shm_{}.dat", name))
    }

    fn channel_capacity(name: &str, config: &Config) -> usize {
        config
            .get::<usize>(&format!("channel.{}.capacity", name))
            .or_else(|| config.get::<usize>("shm.capacity"))
            .unwrap_or(DEFAULT_CAPACITY)
    }
}

impl Backend for ShmBackend {
    fn name(&self) -> &str {
        "shm"
    }

    fn create_input_channel(
        &self,
        name: &str,
        config: &Config,
    ) -> Result<Box<dyn InputChannel>, ChannelError> {
        let path = Self::channel_path(name, config);
        let capacity = Self::channel_capacity(name, config);
        let channel = ShmInputChannel::open_with_capacity(name, path, capacity)?;
        Ok(Box::new(channel))
    }

    fn create_output_channel(
        &self,
        name: &str,
        config: &Config,
    ) -> Result<Box<dyn OutputChannel>, ChannelError> {
        let path = Self::channel_path(name, config);
        let capacity = Self::channel_capacity(name, config);
        let channel = ShmOutputChannel::open_with_capacity(name, path, capacity)?;
        Ok(Box::new(channel))
    }
}
