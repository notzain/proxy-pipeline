use bstr::ByteSlice;
use proxy_core::channel::OutputChannel;
use proxy_core::config::Config;
use proxy_core::envelope::MessageView;
use proxy_core::error::ProxyError;
use proxy_core::handler::{ConfigurableHandler, Handler};
use proxy_core::result::MessageResult;
use tracing::info;

/// Fully backend-agnostic passthrough handler.
#[derive(Default)]
pub struct PrintHandler {
    print_payload: bool,
}

impl PrintHandler {
    pub fn new() -> Self {
        Self { print_payload: true }
    }
}

impl ConfigurableHandler for PrintHandler {
    fn from_config(
        config: &Config,
        _output_channels: Vec<Box<dyn OutputChannel>>,
    ) -> Result<Self, ProxyError> {
        let print_payload = config.get_or("handler.print_payload", true);
        info!(print_payload, "Configured PrintHandler");
        Ok(Self { print_payload })
    }
}

impl Handler for PrintHandler {
    fn on_message_received(&self, channel_name: &str, message: &MessageView<'_>) -> MessageResult {
        if self.print_payload {
            info!(
                channel = %channel_name,
                protocol = message.protocol(),
                ts_ns = message.timestamp_ns(),
                len = message.len(),
                "PrintHandler: {}",
                message.as_bstr()
            );
        }

        MessageResult::Consumed
    }
}
