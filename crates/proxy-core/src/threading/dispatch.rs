use crate::channel::OutputChannel;
use crate::diagnostics::should_log_event_count;
use crate::envelope::{MessageView, PayloadFormat};
use crate::handler::Handler;
use crate::lease::Lease;
use crate::telemetry::MetricsRegistry;
use std::sync::Mutex;
use tracing::warn;

/// Validates envelopes (or wraps raw payloads according to `formats`), records ingress telemetry,
/// dispatches the valid batch to `handler.process_batch()`, and settles all leases.
///
/// Matches C++ `Core::Threading::Detail::dispatchReceivedBatch`.
pub fn dispatch_received_batch(
    handler: &dyn Handler,
    channel_name: &str,
    raw_messages: &[&[u8]],
    formats: &[PayloadFormat],
    leases: &mut [Lease],
    reject_channel: Option<&dyn OutputChannel>,
    invalid_envelope_count: &mut u64,
    handler_mutex: Option<&Mutex<()>>,
) {
    if raw_messages.is_empty() {
        return;
    }

    let metrics = MetricsRegistry::global();
    let msg_ingress = metrics.counter("messages_ingress_total");
    let bytes_ingress = metrics.counter("bytes_ingress_total");
    let msg_dropped = metrics.counter("messages_dropped_total");

    let mut valid_views = Vec::with_capacity(raw_messages.len());
    let mut valid_leases = Vec::with_capacity(leases.len());
    let mut batch_bytes: usize = 0;

    for (i, &raw) in raw_messages.iter().enumerate() {
        let format = formats.get(i).copied().unwrap_or(PayloadFormat::Enveloped);
        match MessageView::parse(raw, format) {
            Ok(view) => {
                batch_bytes += raw.len();
                valid_views.push(view);
                if i < leases.len() {
                    valid_leases.push(std::mem::take(&mut leases[i]));
                }
            }
            Err(e) => {
                if i < leases.len() {
                    leases[i].reject();
                }
                *invalid_envelope_count += 1;
                msg_dropped.increment();
                if should_log_event_count(*invalid_envelope_count) {
                    warn!(
                        channel = %channel_name,
                        error = %e,
                        count = *invalid_envelope_count,
                        "Discarding malformed envelope"
                    );
                }
            }
        }
    }

    if valid_views.is_empty() {
        return;
    }

    msg_ingress.add(valid_views.len() as u64);
    bytes_ingress.add(batch_bytes as u64);

    if let Some(mtx) = handler_mutex {
        let _guard = mtx.lock().unwrap();
        handler.process_batch(channel_name, &valid_views, &mut valid_leases, reject_channel);
    } else {
        handler.process_batch(channel_name, &valid_views, &mut valid_leases, reject_channel);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::channel::{ChannelError, OutputChannel};
    use crate::envelope::{EnvelopeHeader, HEADER_SIZE};
    use crate::lease::Settler;
    use crate::result::{DropError, MessageResult};
    use std::io::IoSlice;
    use std::sync::atomic::{AtomicU32, AtomicUsize, Ordering};
    use std::sync::Arc;
    use zerocopy::IntoBytes;

    struct TrackedSettler(Arc<AtomicU32>);
    impl Settler for TrackedSettler {
        fn settle(&self, outcome: Settlement) {
            let v = match outcome {
                Settlement::Ack => 1,
                Settlement::Reject => 2,
                Settlement::Release => 3,
            };
            self.0.store(v, Ordering::SeqCst);
        }
    }

    use crate::lease::Settlement;

    struct MockDlq {
        sent: Mutex<Vec<Vec<u8>>>,
    }
    impl OutputChannel for MockDlq {
        fn name(&self) -> &str {
            "dlq"
        }
        fn send(&self, data: &[u8]) -> Result<usize, ChannelError> {
            self.sent.lock().unwrap().push(data.to_vec());
            Ok(data.len())
        }
        fn send_vectored(&self, _bufs: &[IoSlice<'_>]) -> Result<usize, ChannelError> {
            Ok(0)
        }
    }

    struct MockHandler {
        batch_calls: AtomicUsize,
    }
    impl Handler for MockHandler {
        fn on_message_received(&self, _ch: &str, msg: &MessageView<'_>) -> MessageResult {
            if msg.payload() == b"drop_me" {
                MessageResult::Dropped(DropError::VALIDATION_FAILED)
            } else {
                MessageResult::Consumed
            }
        }
        fn on_batch_received(
            &self,
            ch: &str,
            messages: &[MessageView<'_>],
            out_results: &mut [MessageResult],
        ) {
            self.batch_calls.fetch_add(1, Ordering::SeqCst);
            for (i, m) in messages.iter().enumerate() {
                out_results[i] = self.on_message_received(ch, m);
            }
        }
    }

    #[test]
    fn test_dispatch_mixed_enveloped_raw_and_malformed() {
        let mut valid_env = vec![0u8; HEADER_SIZE + 2];
        EnvelopeHeader::new(1, 0, 2, 100)
            .write_to_prefix(&mut valid_env)
            .unwrap();
        valid_env[HEADER_SIZE..].copy_from_slice(b"ok");

        let raw_drop = b"drop_me";
        let malformed = b"bad";

        let s1 = Arc::new(AtomicU32::new(0));
        let s2 = Arc::new(AtomicU32::new(0));
        let s3 = Arc::new(AtomicU32::new(0));

        let mut leases = vec![
            Lease::from_settler(TrackedSettler(s1.clone())),
            Lease::from_settler(TrackedSettler(s2.clone())),
            Lease::from_settler(TrackedSettler(s3.clone())),
        ];
        let raw_messages: Vec<&[u8]> = vec![&valid_env, raw_drop, malformed];
        let formats = vec![
            PayloadFormat::Enveloped,
            PayloadFormat::Raw,
            PayloadFormat::Enveloped,
        ];

        let dlq = MockDlq {
            sent: Mutex::new(Vec::new()),
        };
        let handler = MockHandler {
            batch_calls: AtomicUsize::new(0),
        };
        let mut invalid_count = 0;

        dispatch_received_batch(
            &handler,
            "in_ch",
            &raw_messages,
            &formats,
            &mut leases,
            Some(&dlq),
            &mut invalid_count,
            None,
        );

        assert_eq!(handler.batch_calls.load(Ordering::SeqCst), 1);
        assert_eq!(invalid_count, 1);
        assert_eq!(s1.load(Ordering::SeqCst), 1); // Ack
        assert_eq!(s2.load(Ordering::SeqCst), 2); // Reject (dropped by handler)
        assert_eq!(s3.load(Ordering::SeqCst), 2); // Reject (malformed envelope)
        assert_eq!(dlq.sent.lock().unwrap().as_slice(), &[raw_drop.to_vec()]);
    }
}
