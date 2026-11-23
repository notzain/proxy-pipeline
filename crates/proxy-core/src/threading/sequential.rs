use super::dispatch::dispatch_frames;
use crate::backend::MessageResultObserver;
use crate::channel::{ChannelError, InputChannel, OutputChannel};
use crate::error::ProxyError;
use crate::frame::IngressFrame;
use crate::handler::{DispatchMetrics, Handler};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};
use tracing::error;

/// Single-threaded sequential execution strategy.
pub struct SequentialStrategy {
    poll_timeout: Duration,
    step_interval: Duration,
}

impl Default for SequentialStrategy {
    fn default() -> Self {
        Self {
            poll_timeout: Duration::from_millis(10),
            step_interval: Duration::from_millis(50),
        }
    }
}

impl SequentialStrategy {
    pub(crate) fn execute(
        &self,
        mut input_channels: Vec<Box<dyn InputChannel>>,
        reject_channel: Option<Box<dyn OutputChannel>>,
        handler: Arc<dyn Handler>,
        observer: Option<Arc<dyn MessageResultObserver>>,
        running: Arc<AtomicBool>,
        metrics: &DispatchMetrics,
    ) -> Result<(), ProxyError> {
        const BATCH_SIZE: usize = 64;

        let mut frames: [IngressFrame; BATCH_SIZE] = std::array::from_fn(|_| IngressFrame::empty());
        let mut last_step = Instant::now();
        let mut invalid_envelope_count: u64 = 0;
        let dlq = reject_channel.as_deref();

        while running.load(Ordering::Relaxed) {
            for channel in &mut input_channels {
                if !running.load(Ordering::Relaxed) {
                    break;
                }
                if channel.is_ingress_paused() {
                    std::thread::sleep(Duration::from_millis(1));
                    continue;
                }

                match channel.receive_batch(&mut frames, Some(self.poll_timeout)) {
                    Ok(n) if n > 0 => {
                        let count = n.min(BATCH_SIZE);
                        dispatch_frames(
                            handler.as_ref(),
                            channel.name(),
                            &mut frames[..count],
                            dlq,
                            observer.as_deref(),
                            &mut invalid_envelope_count,
                            metrics,
                        );
                    }
                    Ok(_) | Err(ChannelError::Timeout) => {}
                    Err(e) => {
                        error!(channel = %channel.name(), error = %e, "Channel batch receive error");
                    }
                }
            }

            if last_step.elapsed() >= self.step_interval {
                handler.step();
                last_step = Instant::now();
            }
        }

        Ok(())
    }
}
