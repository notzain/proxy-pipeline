use crate::{UdsInputChannel, UdsOutputChannel};
use proxy_core::backend::Backend;
use proxy_core::channel::{ChannelError, InputChannel, OutputChannel};
use proxy_core::config::Config;

/// UNIX Domain Socket transport backend factory.
#[derive(Debug, Default)]
pub struct UdsBackend;

impl Backend for UdsBackend {
    fn name(&self) -> &str {
        "uds"
    }

    fn create_input_channel(
        &self,
        name: &str,
        config: &Config,
    ) -> Result<Box<dyn InputChannel>, ChannelError> {
        let path = config
            .get::<String>(&format!("channel.{}.path", name))
            .or_else(|| config.get::<String>("uds.path"))
            .unwrap_or_else(|| format!("/tmp/proxy_uds_{}.sock", name));

        let channel = UdsInputChannel::bind(name, path)?;
        Ok(Box::new(channel))
    }

    fn create_output_channel(
        &self,
        name: &str,
        config: &Config,
    ) -> Result<Box<dyn OutputChannel>, ChannelError> {
        let dest_path = config
            .get::<String>(&format!("channel.{}.dest_path", name))
            .or_else(|| config.get::<String>(&format!("channel.{}.path", name)))
            .or_else(|| config.get::<String>("uds.dest_path"))
            .unwrap_or_else(|| format!("/tmp/proxy_uds_{}.sock", name));

        let channel = UdsOutputChannel::connect(name, dest_path)?;
        Ok(Box::new(channel))
    }
}
