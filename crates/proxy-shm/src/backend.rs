use crate::ring_buffer::{ShmInputChannel, ShmOutputChannel};
use proxy_core::backend::Backend;
use proxy_core::channel::{ChannelError, InputChannel, OutputChannel};
use proxy_core::config::Config;

/// Shared Memory (SHM) transport backend factory.
#[derive(Debug, Default)]
pub struct ShmBackend;

impl Backend for ShmBackend {
    fn name(&self) -> &str {
        "shm"
    }

    fn create_input_channel(
        &self,
        name: &str,
        config: &Config,
    ) -> Result<Box<dyn InputChannel>, ChannelError> {
        let path = config
            .get::<String>(&format!("channel.{}.path", name))
            .or_else(|| config.get::<String>("shm.path"))
            .unwrap_or_else(|| format!("/tmp/proxy_shm_{}.dat", name));

        let channel = ShmInputChannel::open(name, path)?;
        Ok(Box::new(channel))
    }

    fn create_output_channel(
        &self,
        name: &str,
        config: &Config,
    ) -> Result<Box<dyn OutputChannel>, ChannelError> {
        let path = config
            .get::<String>(&format!("channel.{}.path", name))
            .or_else(|| config.get::<String>("shm.path"))
            .unwrap_or_else(|| format!("/tmp/proxy_shm_{}.dat", name));

        let channel = ShmOutputChannel::open(name, path)?;
        Ok(Box::new(channel))
    }
}
