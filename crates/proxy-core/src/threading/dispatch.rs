use crate::channel::OutputChannel;
use crate::diagnostics::should_log_event_count;
use crate::frame::IngressFrame;
use crate::handler::Handler;
use crate::lease::Settlement;
use crate::telemetry::{Counter, MetricsRegistry};
use std::sync::{Arc, Mutex, OnceLock};
use tracing::warn;

fn ingress_counters() -> (
    &'static Arc<Counter>,
    &'static Arc<Counter>,
    &'static Arc<Counter>,
) {
    static MSG_INGRESS: OnceLock<Arc<Counter>> = OnceLock::new();
    static BYTES_INGRESS: OnceLock<Arc<Counter>> = OnceLock::new();
    static MSG_DROPPED: OnceLock<Arc<Counter>> = OnceLock::new();
    let reg = MetricsRegistry::global();
    (
        MSG_INGRESS.get_or_init(|| reg.counter("messages_ingress_total")),
        BYTES_INGRESS.get_or_init(|| reg.counter("bytes_ingress_total")),
        MSG_DROPPED.get_or_init(|| reg.counter("messages_dropped_total")),
    )
}

/// Validates envelopes (or wraps raw payloads), records ingress telemetry,
/// dispatches the valid batch to `handler.process_frames()`, and settles all frames.
///
/// Pure safe Rust with zero `unsafe` and zero heap allocations for batches <= 64 frames.
pub fn dispatch_frames(
    handler: &dyn Handler,
    channel_name: &str,
    frames: &mut [IngressFrame],
    reject_channel: Option<&dyn OutputChannel>,
    invalid_envelope_count: &mut u64,
    handler_mutex: Option<&Mutex<()>>,
) {
    if frames.is_empty() {
        return;
    }

    let (msg_ingress, bytes_ingress, msg_dropped) = ingress_counters();
    let mut batch_bytes: usize = 0;

    let mut stack_valid_indices = [0usize; 64];
    let mut heap_valid_indices = Vec::new();
    let mut valid_count = 0usize;
    let use_stack = frames.len() <= 64;
    if !use_stack {
        heap_valid_indices.reserve(frames.len());
    }

    for (i, frame) in frames.iter_mut().enumerate() {
        let raw_len = frame.len();
        match frame.resolve_message_view() {
            Ok(_) => {
                batch_bytes += raw_len;
                if use_stack {
                    stack_valid_indices[valid_count] = i;
                } else {
                    heap_valid_indices.push(i);
                }
                valid_count += 1;
            }
            Err(e) => {
                frame.settle(Settlement::Reject);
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

    if valid_count == 0 {
        return;
    }

    msg_ingress.add(valid_count as u64);
    bytes_ingress.add(batch_bytes as u64);

    let valid_indices: &[usize] = if use_stack {
        &stack_valid_indices[..valid_count]
    } else {
        &heap_valid_indices
    };

    if let Some(mtx) = handler_mutex {
        let _guard = mtx.lock().unwrap();
        handler.process_frames(channel_name, frames, valid_indices, reject_channel);
    } else {
        handler.process_frames(channel_name, frames, valid_indices, reject_channel);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::channel::{ChannelError, OutputChannel};
    use crate::envelope::{EnvelopeHeader, MessageView, PayloadFormat, HEADER_SIZE};
    use crate::lease::{Lease, Settler};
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
        let valid_static: &'static [u8] = Box::leak(valid_env.into_boxed_slice());

        let raw_drop: &'static [u8] = b"drop_me";
        let malformed: &'static [u8] = b"bad";

        let s1 = Arc::new(AtomicU32::new(0));
        let s2 = Arc::new(AtomicU32::new(0));
        let s3 = Arc::new(AtomicU32::new(0));

        let mut frames = [
            IngressFrame::empty(),
            IngressFrame::empty(),
            IngressFrame::empty(),
        ];
        frames[0].assign_static(
            valid_static,
            Lease::from_settler(TrackedSettler(s1.clone())),
            PayloadFormat::Enveloped,
        );
        frames[1].assign_static(
            raw_drop,
            Lease::from_settler(TrackedSettler(s2.clone())),
            PayloadFormat::Raw,
        );
        frames[2].assign_static(
            malformed,
            Lease::from_settler(TrackedSettler(s3.clone())),
            PayloadFormat::Enveloped,
        );

        let dlq = MockDlq {
            sent: Mutex::new(Vec::new()),
        };
        let handler = MockHandler {
            batch_calls: AtomicUsize::new(0),
        };
        let mut invalid_count = 0;

        dispatch_frames(
            &handler,
            "in_ch",
            &mut frames,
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
