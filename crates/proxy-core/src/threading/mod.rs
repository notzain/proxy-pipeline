pub mod dedicated;
pub mod dispatch;
pub mod pool;
pub mod sequential;
pub mod step_scheduler;

pub use dedicated::DedicatedThreadStrategy;
pub use pool::ThreadPoolStrategy;
pub use sequential::SequentialStrategy;

use crate::backend::MessageResultObserver;
use crate::channel::{InputChannel, OutputChannel};
use crate::error::ProxyError;
use crate::handler::{DispatchMetrics, Handler};
use std::sync::atomic::AtomicBool;
use std::sync::Arc;

/// Closed set of execution strategies for dispatching ingress channels to a `Handler`.
pub enum ExecutionStrategy {
    Sequential(SequentialStrategy),
    Dedicated(DedicatedThreadStrategy),
    ThreadPool(ThreadPoolStrategy),
}

impl Default for ExecutionStrategy {
    fn default() -> Self {
        Self::Dedicated(DedicatedThreadStrategy::default())
    }
}

impl ExecutionStrategy {
    /// Strategy identifier name (`"sequential"`, `"dedicated"`, or `"thread_pool"`).
    pub fn name(&self) -> &str {
        match self {
            Self::Sequential(_) => "sequential",
            Self::Dedicated(_) => "dedicated",
            Self::ThreadPool(_) => "thread_pool",
        }
    }

    /// Executes the ingress and processing loop for the given channels and handler.
    pub fn execute(
        &self,
        input_channels: Vec<Box<dyn InputChannel>>,
        reject_channel: Option<Box<dyn OutputChannel>>,
        handler: Arc<dyn Handler>,
        observer: Option<Arc<dyn MessageResultObserver>>,
        running: Arc<AtomicBool>,
    ) -> Result<(), ProxyError> {
        let metrics = DispatchMetrics::new();
        match self {
            Self::Sequential(s) => s.execute(input_channels, reject_channel, handler, observer, running, &metrics),
            Self::Dedicated(s) => s.execute(input_channels, reject_channel, handler, observer, running, &metrics),
            Self::ThreadPool(s) => s.execute(input_channels, reject_channel, handler, observer, running, &metrics),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::channel::ChannelError;
    use crate::envelope::{EnvelopeHeader, MessageView, HEADER_SIZE};
    use crate::handler::Handler;
    use crate::lease::{Lease, Settler, Settlement};
    use crate::result::{DropError, MessageResult};
    use std::collections::VecDeque;
    use std::sync::atomic::{AtomicU32, AtomicUsize, Ordering};
    use std::time::Duration;
    use zerocopy::IntoBytes;

    struct FlagSettler(Arc<AtomicU32>);
    impl Settler for FlagSettler {
        fn settle(&self, outcome: Settlement) {
            let v = match outcome {
                Settlement::Ack => 1,
                Settlement::Reject => 2,
                Settlement::Release => 3,
            };
            self.0.store(v, Ordering::SeqCst);
        }
    }

    struct MockInput {
        name: String,
        items: VecDeque<(Vec<u8>, bool, Arc<AtomicU32>)>,
        running: Arc<AtomicBool>,
        remaining_expected: Arc<AtomicUsize>,
    }

    impl InputChannel for MockInput {
        fn name(&self) -> &str {
            &self.name
        }

        fn receive_batch(
            &mut self,
            frames: &mut [crate::frame::IngressFrame],
            _timeout: Option<Duration>,
        ) -> Result<usize, ChannelError> {
            let mut count = 0;
            for frame in frames.iter_mut() {
                if let Some((bytes, is_raw, flag)) = self.items.pop_front() {
                    let lease = Lease::from_settler(FlagSettler(flag));
                    let leaked: &'static [u8] = Box::leak(bytes.into_boxed_slice());
                    let fmt = if is_raw {
                        crate::envelope::PayloadFormat::Raw
                    } else {
                        crate::envelope::PayloadFormat::Enveloped
                    };
                    frame.assign_static(leaked, lease, fmt);
                    if self.remaining_expected.fetch_sub(1, Ordering::SeqCst) == 1 {
                        let r = self.running.clone();
                        std::thread::spawn(move || {
                            std::thread::sleep(Duration::from_millis(30));
                            r.store(false, Ordering::SeqCst);
                        });
                    }
                    count += 1;
                } else {
                    break;
                }
            }
            if count > 0 {
                Ok(count)
            } else {
                std::thread::sleep(Duration::from_millis(2));
                Err(ChannelError::Timeout)
            }
        }
    }

    struct CountingHandler {
        ack_count: AtomicUsize,
        drop_count: AtomicUsize,
    }

    impl Handler for CountingHandler {
        fn on_message_received(&self, _ch: &str, msg: &MessageView<'_>) -> MessageResult {
            if msg.payload() == b"drop" {
                self.drop_count.fetch_add(1, Ordering::SeqCst);
                MessageResult::Dropped(DropError::VALIDATION_FAILED)
            } else {
                self.ack_count.fetch_add(1, Ordering::SeqCst);
                MessageResult::Consumed
            }
        }
    }

    fn make_enveloped(payload: &[u8]) -> Vec<u8> {
        let mut buf = vec![0u8; HEADER_SIZE + payload.len()];
        EnvelopeHeader::new(1, 0, payload.len() as u64, 100)
            .write_to_prefix(&mut buf)
            .unwrap();
        buf[HEADER_SIZE..].copy_from_slice(payload);
        buf
    }

    fn run_strategy_smoke(strategy: &ExecutionStrategy) {
        let running = Arc::new(AtomicBool::new(true));
        let remaining = Arc::new(AtomicUsize::new(3));
        let f1 = Arc::new(AtomicU32::new(0));
        let f2 = Arc::new(AtomicU32::new(0));
        let f3 = Arc::new(AtomicU32::new(0));

        let mut items = VecDeque::new();
        items.push_back((make_enveloped(b"hello"), false, f1.clone()));
        items.push_back((b"raw_ok".to_vec(), true, f2.clone()));
        items.push_back((make_enveloped(b"drop"), false, f3.clone()));

        let input = Box::new(MockInput {
            name: "mock_in".to_string(),
            items,
            running: running.clone(),
            remaining_expected: remaining,
        });
        let handler = Arc::new(CountingHandler {
            ack_count: AtomicUsize::new(0),
            drop_count: AtomicUsize::new(0),
        });

        strategy
            .execute(vec![input], None, handler.clone(), None, running)
            .expect("strategy execute failed");

        assert_eq!(handler.ack_count.load(Ordering::SeqCst), 2);
        assert_eq!(handler.drop_count.load(Ordering::SeqCst), 1);
        assert_eq!(f1.load(Ordering::SeqCst), 1); // Ack
        assert_eq!(f2.load(Ordering::SeqCst), 1); // Ack (raw leased)
        assert_eq!(f3.load(Ordering::SeqCst), 2); // Reject (dropped)
    }

    #[test]
    fn test_all_strategies_dispatch_and_settle() {
        run_strategy_smoke(&ExecutionStrategy::Sequential(SequentialStrategy::default()));
        run_strategy_smoke(&ExecutionStrategy::Dedicated(DedicatedThreadStrategy::default()));
        run_strategy_smoke(&ExecutionStrategy::ThreadPool(ThreadPoolStrategy::new(2, 64)));
    }
}
