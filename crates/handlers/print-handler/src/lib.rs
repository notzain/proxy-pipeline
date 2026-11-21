use proxy_core::backend::Backend;
use proxy_core::config::Config;
use proxy_core::envelope::MessageView;
use proxy_core::error::ProxyError;
use proxy_core::handler::{ConfigurableHandler, Handler};
use proxy_core::result::MessageResult;
use std::sync::Arc;
use tracing::info;

fn format_payload_fast(bytes: &[u8]) -> String {
    if let Ok(text) = std::str::from_utf8(bytes) {
        if !text.chars().any(|c| c.is_control() && c != '\n' && c != '\t' && c != '\r') {
            return text.to_string();
        }
    }

    let mut out = String::with_capacity(bytes.len() * 4);
    for &b in bytes {
        if b.is_ascii_graphic() || b == b' ' {
            out.push(b as char);
        } else {
            use std::fmt::Write;
            let _ = write!(out, "\\x{:02x}", b);
        }
    }
    out
}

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
    fn from_config(config: &Config, _backend: &Arc<dyn Backend>) -> Result<Self, ProxyError> {
        let print_payload = config.get_or("handler.print_payload", true);
        info!(print_payload, "Configured PrintHandler");
        Ok(Self { print_payload })
    }
}

impl Handler for PrintHandler {
    fn on_message_received(&self, channel_name: &str, message: &MessageView<'_>) -> MessageResult {
        if self.print_payload {
            let formatted = format_payload_fast(message);
            info!(
                channel = %channel_name,
                protocol = message.protocol(),
                ts_ns = message.timestamp_ns(),
                len = message.len(),
                "PrintHandler: {}",
                formatted
            );
        }

        MessageResult::Consumed
    }
}
