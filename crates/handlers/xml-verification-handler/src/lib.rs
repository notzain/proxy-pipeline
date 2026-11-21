mod xsd_libxml2;

use proxy_core::backend::Backend;
use proxy_core::channel::OutputChannel;
use proxy_core::config::Config;
use proxy_core::envelope::MessageView;
use proxy_core::error::ProxyError;
use proxy_core::handler::{ConfigurableHandler, Handler};
use proxy_core::result::{DropError, MessageResult};
use proxy_core::should_log_event_count;
use proxy_core::traits::{HandlerProtocol, HandlerRole};
use std::fs;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use tracing::{debug, info, warn};
use xsd_libxml2::CompiledSchema;

/// Generic, XSD 1.0 compliant schema validator backed by `libxml2` thread-local contexts.
pub struct XmlVerificationHandler {
    xsd_path: Option<PathBuf>,
    schema: CompiledSchema,
    output_channel: Option<Box<dyn OutputChannel>>,
    worker_pool: Option<rayon::ThreadPool>,
    rejected_count: AtomicU64,
    primary_caller: Mutex<Option<std::thread::ThreadId>>,
    external_pool_detected: AtomicBool,
}

impl XmlVerificationHandler {
    pub fn with_schema(schema: CompiledSchema) -> Self {
        Self {
            xsd_path: None,
            schema,
            output_channel: None,
            worker_pool: None,
            rejected_count: AtomicU64::new(0),
            primary_caller: Mutex::new(None),
            external_pool_detected: AtomicBool::new(false),
        }
    }

    pub fn xsd_path(&self) -> Option<&PathBuf> {
        self.xsd_path.as_ref()
    }

    pub fn set_output_channel(&mut self, channel: Box<dyn OutputChannel>) {
        self.output_channel = Some(channel);
    }

    /// Generic validation of XML data against the pre-compiled XSD Schema.
    pub fn validate_payload(&self, xml_bytes: &[u8]) -> Result<(), String> {
        // Fast-path framing check matching C++ XmlSchemaValidator:
        // allows leading/trailing whitespace while ensuring '<...>' tag framing.
        let trimmed = xml_bytes.trim_ascii();
        if trimmed.len() < 3 || trimmed[0] != b'<' || trimmed[trimmed.len() - 1] != b'>' {
            return Err("Malformed XML framing".to_string());
        }

        self.schema.validate(xml_bytes).map_err(|e| e.to_string())
    }
}

impl ConfigurableHandler for XmlVerificationHandler {
    fn from_config(config: &Config, backend: &Arc<dyn Backend>) -> Result<Self, ProxyError> {
        let (xsd_path, schema_content) = if let Some(inline) = config.get::<String>("xml.xsd_content")
        {
            info!("Compiling inline XSD schema from 'xml.xsd_content'");
            (None, inline)
        } else if let Some(xsd_path_str) = config.get::<String>("xml.xsd_path") {
            let p = PathBuf::from(&xsd_path_str);
            if !p.exists() {
                return Err(ProxyError::Handler(format!(
                    "XSD file does not exist: {}",
                    p.display()
                )));
            }
            let content = fs::read_to_string(&p).map_err(|e| {
                ProxyError::Handler(format!("Failed to read XSD file '{}': {}", p.display(), e))
            })?;
            info!(xsd = %p.display(), "Compiling generic XSD schema");
            (Some(p), content)
        } else {
            return Err(ProxyError::Handler(
                "Missing mandatory configuration: 'xml.xsd_content' or 'xml.xsd_path'".to_string(),
            ));
        };

        let schema = CompiledSchema::parse(schema_content.as_bytes())
            .map_err(|e| ProxyError::Handler(format!("Failed to parse generic XSD schema: {}", e)))?;

        // Bind output channel matching C++ PipelineHandler
        let out_channels: Vec<String> = config
            .get::<Vec<String>>("output_channels")
            .or_else(|| {
                config
                    .get::<String>("handler.output_channel")
                    .map(|s| vec![s])
            })
            .unwrap_or_default();

        let out_name = out_channels.first().ok_or_else(|| {
            ProxyError::Handler("XmlVerificationHandler requires 1 output channel".to_string())
        })?;

        info!(backend = %backend.name(), channel = %out_name, "Binding output channel for XmlVerificationHandler");
        let channel = backend.create_output_channel(out_name, config)?;

        let hw = std::thread::available_parallelism()
            .map(|n| n.get())
            .unwrap_or(4);
        let default_workers = hw.min(4).max(1);
        let worker_threads = config.get_or("xml.worker_threads", default_workers);
        let worker_pool = if worker_threads > 1 {
            Some(
                rayon::ThreadPoolBuilder::new()
                    .num_threads(worker_threads)
                    .build()
                    .map_err(|e| {
                        ProxyError::Handler(format!("Failed to create XML worker pool: {}", e))
                    })?,
            )
        } else {
            None
        };

        Ok(Self {
            xsd_path,
            schema,
            output_channel: Some(channel),
            worker_pool,
            rejected_count: AtomicU64::new(0),
            primary_caller: Mutex::new(None),
            external_pool_detected: AtomicBool::new(false),
        })
    }
}

impl Handler for XmlVerificationHandler {
    fn role(&self) -> HandlerRole {
        HandlerRole::Processor
    }

    fn protocol(&self) -> HandlerProtocol {
        HandlerProtocol::NONE
    }

    fn on_message_received(&self, channel_name: &str, message: &MessageView<'_>) -> MessageResult {
        match self.validate_payload(message) {
            Ok(()) => {
                if let Some(out) = &self.output_channel {
                    if let Err(e) = out.send(message.frame()) {
                        warn!(channel = %out.name(), error = %e, "Failed to forward validated message");
                    }
                }

                debug!(channel = %channel_name, len = message.len(), "XML verified against generic XSD");
                MessageResult::forwarded()
            }
            Err(reason) => {
                let cnt = self.rejected_count.fetch_add(1, Ordering::Relaxed) + 1;
                if should_log_event_count(cnt) {
                    warn!(channel = %channel_name, reason = %reason, count = cnt, "XSD validation rejected message");
                }
                MessageResult::Dropped(DropError::dynamic(400, reason))
            }
        }
    }

    /// Parallel batch validation across available CPU cores via Rayon.
    fn on_batch_received(
        &self,
        channel_name: &str,
        messages: &[MessageView<'_>],
        out_results: &mut [MessageResult],
    ) {
        use rayon::prelude::*;

        let count = messages.len().min(out_results.len());
        if count == 0 {
            return;
        }

        let use_rayon = if count >= 8 && self.worker_pool.is_some() {
            if self.external_pool_detected.load(Ordering::Relaxed) {
                false
            } else {
                let tid = std::thread::current().id();
                let mut guard = self.primary_caller.lock().unwrap();
                match *guard {
                    None => {
                        *guard = Some(tid);
                        true
                    }
                    Some(owner) if owner == tid => true,
                    Some(_) => {
                        self.external_pool_detected.store(true, Ordering::Relaxed);
                        false
                    }
                }
            }
        } else {
            false
        };

        // Small batch fast-path or multi-worker ThreadPoolStrategy: validate sequentially on caller
        // to avoid Rayon work-stealing contention, while still using vectorized send_batch() below.
        if !use_rayon {
            for i in 0..count {
                out_results[i] = match self.validate_payload(&messages[i]) {
                    Ok(()) => MessageResult::forwarded(),
                    Err(reason) => {
                        let cnt = self.rejected_count.fetch_add(1, Ordering::Relaxed) + 1;
                        if should_log_event_count(cnt) {
                            warn!(channel = %channel_name, reason = %reason, count = cnt, "XSD validation rejected message");
                        }
                        MessageResult::Dropped(DropError::dynamic(400, reason))
                    }
                };
            }
        } else {
            let mut validate_parallel = || {
                messages[..count]
                    .par_iter()
                    .zip(out_results[..count].par_iter_mut())
                    .for_each(|(msg, res)| {
                        *res = match self.validate_payload(msg) {
                            Ok(()) => MessageResult::forwarded(),
                            Err(reason) => {
                                let cnt = self.rejected_count.fetch_add(1, Ordering::Relaxed) + 1;
                                if should_log_event_count(cnt) {
                                    warn!(channel = %channel_name, reason = %reason, count = cnt, "XSD validation rejected message");
                                }
                                MessageResult::Dropped(DropError::dynamic(400, reason))
                            }
                        };
                    });
            };

            if let Some(pool) = &self.worker_pool {
                pool.install(validate_parallel);
            } else {
                validate_parallel();
            }
        }

        // Vectorized egress batching matching C++ XmlVerificationHandler (stack-allocated for <= 64)
        if let Some(out) = &self.output_channel {
            if count <= 64 {
                let mut stack_frames: [&[u8]; 64] = [&[]; 64];
                let mut valid_count = 0;
                for i in 0..count {
                    if out_results[i].is_forwarded() {
                        stack_frames[valid_count] = messages[i].frame();
                        valid_count += 1;
                    }
                }
                if valid_count > 0 {
                    if let Err(e) = out.send_batch(&stack_frames[..valid_count]) {
                        warn!(channel = %out.name(), error = %e, count = valid_count, "Failed to forward validated batch");
                    }
                }
            } else {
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

        let schema = CompiledSchema::parse(xsd.as_bytes()).expect("Valid XSD schema");
        let handler = XmlVerificationHandler::with_schema(schema);

        let valid_xml = b"<order><customer>DefenseOps</customer><item>Radar</item><quantity>5</quantity></order>";
        assert!(handler.validate_payload(valid_xml).is_ok());

        let invalid_xml = b"<order><customer>DefenseOps</customer><item>Radar</item><quantity>-5</quantity></order>";
        assert!(handler.validate_payload(invalid_xml).is_err());

        let wrong_root = b"<invoice><id>123</id></invoice>";
        assert!(handler.validate_payload(wrong_root).is_err());
    }

    #[test]
    fn test_batch_validation_with_rayon() {
        use proxy_core::envelope::{EnvelopeHeader, EnvelopeView};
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

        let schema = CompiledSchema::parse(xsd.as_bytes()).expect("Valid XSD schema");
        let handler = XmlVerificationHandler::with_schema(schema);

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

        let views: Vec<MessageView<'_>> = raw_buffers
            .iter()
            .map(|b| MessageView::Enveloped(EnvelopeView::try_from(b.as_slice()).unwrap()))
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
