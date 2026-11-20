use proxy_core::config::Config;
use proxy_core::envelope::EnvelopeView;
use proxy_core::handler::Handler;
use proxy_core::result::MessageResult;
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

impl Handler for PrintHandler {
    fn on_configure(&mut self, config: &Config) -> Result<(), String> {
        self.print_payload = config.get_or("handler.print_payload", true);
        info!(print_payload = self.print_payload, "Configured PrintHandler");
        Ok(())
    }

    fn on_message_received(&self, channel_name: &str, message: &EnvelopeView) -> MessageResult {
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

        // Granular Forwarded (broadcasts across all bound channels, or can target a channel via MessageResult::forward_to("chan"))
        MessageResult::forwarded()
    }
}
