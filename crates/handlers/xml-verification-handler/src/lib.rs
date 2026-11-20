use proxy_core::backend::Backend;
use proxy_core::channel::OutputChannel;
use proxy_core::config::Config;
use proxy_core::envelope::EnvelopeView;
use proxy_core::handler::Handler;
use proxy_core::result::{DropError, MessageResult};
use proxy_core::traits::{HandlerProtocol, HandlerRole};
use std::fs;
use std::path::PathBuf;
use std::sync::Arc;
use tracing::{debug, info, warn};
use xmlschema::{parse_schema, validate, Schema};

/// Generic, fully compliant XSD schema validator in pure safe Rust.
///
/// Matches C++ `XmlVerificationHandler` / `XmlSchemaValidator` semantics 1:1:
/// - Reads any arbitrary XSD schema from disk (`xml.xsd_path`) or embedded string.
/// - Validates any arbitrary XML payload without knowing message structure in advance.
/// - Binds and owns its output channel, transmitting validated payloads directly (including vectorized `send_batch`).
/// - Fully thread-safe (`Send + Sync`) with zero unsafe code.
#[derive(Default)]
pub struct XmlVerificationHandler {
    xsd_path: Option<PathBuf>,
    schema: Option<Schema>,
    output_channel: Option<Box<dyn OutputChannel>>,
}

impl XmlVerificationHandler {
    pub fn is_schema_loaded(&self) -> bool {
        self.schema.is_some()
    }

    pub fn set_output_channel(&mut self, channel: Box<dyn OutputChannel>) {
        self.output_channel = Some(channel);
    }

    /// Generic validation of XML data against the pre-compiled XSD Schema.
    pub fn validate_payload(&self, xml_bytes: &[u8]) -> Result<(), String> {
        let Some(schema) = &self.schema else {
            return Err("No XSD schema loaded".to_string());
        };

        // Fast-path framing check matching C++: ensures basic '<' and '>' tag framing
        if xml_bytes.len() < 3 || xml_bytes[0] != b'<' || xml_bytes[xml_bytes.len() - 1] != b'>' {
            return Err("Malformed XML framing".to_string());
        }

        let xml_str = std::str::from_utf8(xml_bytes)
            .map_err(|e| format!("Invalid UTF-8 XML payload: {}", e))?;

        let doc = oxml::parse(xml_str)
            .map_err(|e| format!("XML parse error: {}", e))?;

        let report = validate(&doc, schema);
        if report.is_valid() {
            return Ok(());
        }

        let first_err = report
            .violations
            .first()
            .map(|v| v.to_string())
            .unwrap_or_else(|| "XSD validation failure".to_string());
        Err(first_err)
    }
}

impl Handler for XmlVerificationHandler {
    fn role(&self) -> HandlerRole {
        HandlerRole::Processor
    }

    fn protocol(&self) -> HandlerProtocol {
        HandlerProtocol::NONE
    }

    fn on_configure(&mut self, config: &Config, backend: &Arc<dyn Backend>) -> Result<(), String> {
        let xsd_path_str = config
            .get::<String>("xml.xsd_path")
            .ok_or_else(|| "Missing mandatory configuration: 'xml.xsd_path'".to_string())?;

        let p = PathBuf::from(&xsd_path_str);
        if !p.exists() {
            return Err(format!("XSD file does not exist: {}", p.display()));
        }

        let schema_content = fs::read_to_string(&p)
            .map_err(|e| format!("Failed to read XSD file '{}': {}", p.display(), e))?;

        let schema = parse_schema(&schema_content)
            .map_err(|e| format!("Failed to parse generic XSD schema '{}': {}", p.display(), e))?;

        info!(xsd = %p.display(), "Compiled generic XSD schema");
        self.xsd_path = Some(p);
        self.schema = Some(schema);

        // Bind output channel matching C++ PipelineHandler
        let out_channels: Vec<String> = config
            .get::<Vec<String>>("output_channels")
            .or_else(|| {
                config
                    .get::<String>("handler.output_channel")
                    .map(|s| vec![s])
            })
            .unwrap_or_default();

        if let Some(out_name) = out_channels.first() {
            info!(backend = %backend.name(), channel = %out_name, "Binding output channel for XmlVerificationHandler");
            let channel = backend
                .create_output_channel(out_name, config)
                .map_err(|e| format!("Failed to create output channel '{}': {}", out_name, e))?;
            self.output_channel = Some(channel);
        }

        Ok(())
    }

    fn on_message_received(&self, channel_name: &str, message: &EnvelopeView) -> MessageResult {
        match self.validate_payload(message) {
            Ok(()) => {
                let out_name = if let Some(out) = &self.output_channel {
                    if let Err(e) = out.send(message.frame()) {
                        warn!(channel = %out.name(), error = %e, "Failed to forward validated message");
                    }
                    out.name().to_string()
                } else {
                    "default".to_string()
                };

                debug!(channel = %channel_name, len = message.len(), "XML verified against generic XSD");
                MessageResult::forward_to(out_name)
            }
            Err(reason) => {
                warn!(channel = %channel_name, reason = %reason, "XSD validation rejected message");
                MessageResult::Dropped(DropError::dynamic(400, reason))
            }
        }
    }

    /// Parallel batch validation across available CPU cores via Rayon.
    fn on_batch_received(
        &self,
        channel_name: &str,
        messages: &[EnvelopeView],
        out_results: &mut [MessageResult],
    ) {
        use rayon::prelude::*;

        let count = messages.len().min(out_results.len());
        if count == 0 {
            return;
        }

        // Small batch fast-path: avoid thread dispatch overhead for tiny batches (< 8)
        if count < 8 {
            for i in 0..count {
                out_results[i] = self.on_message_received(channel_name, &messages[i]);
            }
            return;
        }

        // Rayon parallel iterator: concurrently validates XML documents without data races
        messages[..count]
            .par_iter()
            .zip(out_results[..count].par_iter_mut())
            .for_each(|(msg, res)| {
                *res = match self.validate_payload(msg) {
                    Ok(()) => {
                        let out_name = self.output_channel.as_ref().map(|out| out.name().to_string()).unwrap_or_else(|| "default".to_string());
                        MessageResult::forward_to(out_name)
                    }
                    Err(reason) => MessageResult::Dropped(DropError::dynamic(400, reason)),
                };
            });

        // Vectorized egress batching matching C++ XmlVerificationHandler
        if let Some(out) = &self.output_channel {
            let mut valid_frames = Vec::with_capacity(count);
            for i in 0..count {
                if out_results[i].is_forwarded() {
                    valid_frames.push(messages[i].frame());
                }
            }
            if !valid_frames.is_empty() {
                if let Err(e) = out.send_batch(&valid_frames) {
                    warn!(channel = %out.name(), error = %e, count = valid_frames.len(), "Failed to forward validated batch");
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_generic_order_xsd_validation() {
        let xsd = r#"<?xml version="1.0" encoding="UTF-8"?>
<xs:schema xmlns:xs="http://www.w3.org/2001/XMLSchema">
    <xs:element name="order">
        <xs:complexType>
            <xs:sequence>
                <xs:element name="customer" type="xs:string"/>
                <xs:element name="item" type="xs:string"/>
                <xs:element name="quantity" type="xs:positiveInteger"/>
            </xs:sequence>
        </xs:complexType>
    </xs:element>
</xs:schema>"#;

        let schema = parse_schema(xsd).expect("Valid XSD schema");
        let handler = XmlVerificationHandler {
            xsd_path: None,
            schema: Some(schema),
            output_channel: None,
        };

        let valid_xml = b"<order><customer>DefenseOps</customer><item>Radar</item><quantity>5</quantity></order>";
        assert!(handler.validate_payload(valid_xml).is_ok());

        let invalid_xml = b"<order><customer>DefenseOps</customer><item>Radar</item><quantity>-5</quantity></order>";
        assert!(handler.validate_payload(invalid_xml).is_err());

        let wrong_root = b"<invoice><id>123</id></invoice>";
        assert!(handler.validate_payload(wrong_root).is_err());
    }

    #[test]
    fn test_batch_validation_with_rayon() {
        use proxy_core::envelope::EnvelopeHeader;
        use zerocopy::IntoBytes;

        let xsd = r#"<?xml version="1.0" encoding="UTF-8"?>
<xs:schema xmlns:xs="http://www.w3.org/2001/XMLSchema">
    <xs:element name="order">
        <xs:complexType>
            <xs:sequence>
                <xs:element name="customer" type="xs:string"/>
                <xs:element name="item" type="xs:string"/>
                <xs:element name="quantity" type="xs:positiveInteger"/>
            </xs:sequence>
        </xs:complexType>
    </xs:element>
</xs:schema>"#;

        let schema = parse_schema(xsd).expect("Valid XSD schema");
        let handler = XmlVerificationHandler {
            xsd_path: None,
            schema: Some(schema),
            output_channel: None,
        };

        let valid_xml: &[u8] = b"<order><customer>Alpha</customer><item>Radar</item><quantity>10</quantity></order>";
        let invalid_xml: &[u8] = b"<order><customer>Beta</customer><item>Radar</item><quantity>-1</quantity></order>";

        let mut raw_buffers = Vec::new();
        for i in 0..16 {
            let payload = if i % 2 == 0 { valid_xml } else { invalid_xml };
            let header = EnvelopeHeader::new(0x01, 0, payload.len() as u32, 100 + i as u64);
            let mut buf = Vec::new();
            buf.extend_from_slice(header.as_bytes());
            buf.extend_from_slice(payload);
            raw_buffers.push(buf);
        }

        let views: Vec<EnvelopeView> = raw_buffers
            .iter()
            .map(|b| EnvelopeView::try_from(b.as_slice()).unwrap())
            .collect();

        let mut results = vec![MessageResult::forwarded(); 16];
        handler.on_batch_received("test_ch", &views, &mut results);

        for (i, res) in results.iter().enumerate() {
            if i % 2 == 0 {
                assert!(matches!(res, MessageResult::Forwarded { .. }));
            } else {
                assert!(matches!(res, MessageResult::Dropped(_)));
            }
        }
    }
}
