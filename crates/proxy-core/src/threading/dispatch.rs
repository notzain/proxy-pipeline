use crate::backend::MessageResultObserver;
use crate::channel::OutputChannel;
use crate::diagnostics::should_log_event_count;
use crate::frame::IngressFrame;
use crate::handler::{DispatchMetrics, Handler};
use crate::lease::Settlement;
use smallvec::SmallVec;
use tracing::warn;

/// Validates envelopes (or wraps raw payloads), records ingress telemetry,
/// dispatches the valid batch to `handler.process_frames()`, and settles all frames.
///
/// Pure safe Rust with zero `unsafe` and zero heap allocations for batches <= 64 frames.
pub fn dispatch_frames(
    handler: &dyn Handler,
    channel_name: &str,
    frames: &mut [IngressFrame],
    reject_channel: Option<&dyn OutputChannel>,
    observer: Option<&dyn MessageResultObserver>,
    invalid_envelope_count: &mut u64,
    metrics: &DispatchMetrics,
) {
    if frames.is_empty() {
        return;
    }

    let mut batch_bytes: usize = 0;
    let mut valid_indices: SmallVec<[usize; 64]> = SmallVec::with_capacity(frames.len());

    for (i, frame) in frames.iter_mut().enumerate() {
        let raw_len = frame.len();
        match frame.resolve_message_view() {
            Ok(_) => {
                batch_bytes += raw_len;
                valid_indices.push(i);
            }
            Err(e) => {
                frame.settle(Settlement::Reject);
                *invalid_envelope_count += 1;
                metrics.messages_dropped.increment(1);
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

    if valid_indices.is_empty() {
        return;
    }

    metrics.messages_ingress.increment(valid_indices.len() as u64);
    metrics.bytes_ingress.increment(batch_bytes as u64);

    handler.process_frames(
        channel_name,
        frames,
        &valid_indices,
        reject_channel,
        observer,
        metrics,
    );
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
    use std::sync::{Arc, Mutex};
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
        let recorder = metrics_util::debugging::DebuggingRecorder::new();
        let snapshotter = recorder.snapshotter();

        metrics::with_local_recorder(&recorder, || {
            let metrics = DispatchMetrics::new();
            dispatch_frames(
                &handler,
                "in_ch",
                &mut frames,
                Some(&dlq),
                None,
                &mut invalid_count,
                &metrics,
            );
        });

        let snapshot = snapshotter.snapshot();
        let mut ingress_val = 0u64;
        let mut dropped_val = 0u64;
        for (key, _, _, value) in snapshot.into_vec() {
            if let metrics_util::debugging::DebugValue::Counter(v) = value {
                match key.key().name() {
                    "messages_ingress_total" => ingress_val = v,
                    "messages_dropped_total" => dropped_val = v,
                    _ => {}
                }
            }
        }

        assert_eq!(handler.batch_calls.load(Ordering::SeqCst), 1);
        assert_eq!(invalid_count, 1);
        assert_eq!(ingress_val, 2);
        assert_eq!(dropped_val, 1);
        assert_eq!(s1.load(Ordering::SeqCst), 1); // Ack
        assert_eq!(s2.load(Ordering::SeqCst), 2); // Reject (dropped by handler)
        assert_eq!(s3.load(Ordering::SeqCst), 2); // Reject (malformed envelope)
        assert_eq!(dlq.sent.lock().unwrap().as_slice(), &[raw_drop.to_vec()]);
    }
}
